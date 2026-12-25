#include "ui/history/store.h"

#include "ui/history/locking.h"
#include "leshtl/hash.h"
#include "leshtl/heap.h"
#include "substrate/assert.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <new>
#include <optional>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui::history {

namespace {

// ---------------------------------------------------------------------------
// Bytes, both ways
// ---------------------------------------------------------------------------

[[nodiscard]] std::span<const std::byte> as_bytes(std::string_view text) noexcept {
	return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

[[nodiscard]] std::string_view as_text(std::span<const std::byte> bytes) noexcept {
	return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// ---------------------------------------------------------------------------
// The session id (ADR-0010 §Tier 1: "low 64 bits of the session's uuidv7")
// ---------------------------------------------------------------------------

// Random bytes, from the kernel.
//
// `arc4random_buf` on Apple, `getentropy` elsewhere - both are in libc on the
// two platforms this builds for and neither needs a descriptor, which matters
// because this runs during startup and a shell that opened `/dev/urandom` would
// have to remember to close it. A failure is not fatal: a session id is a
// tie-break, so a degenerate one costs a dedup decision and never correctness.
void random_bytes(void* into, std::size_t count) noexcept {
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
	::arc4random_buf(into, count);
#else
	if (::getentropy(into, count) == 0)
		return;
	// The fallback nobody should ever reach: the clock and the pid, which are
	// not secret and are not meant to be. This is not a key.
	struct ::timespec now {};
	::clock_gettime(CLOCK_REALTIME, &now);
	const std::uint64_t mixed = static_cast<std::uint64_t>(now.tv_nsec) * 0x9E3779B97F4A7C15ull
	                            ^ static_cast<std::uint64_t>(::getpid());
	std::memset(into, 0, count);
	std::memcpy(into, &mixed, count < sizeof(mixed) ? count : sizeof(mixed));
#endif
}

// A uuidv7, both halves, written out in full even though only one is kept.
//
// RFC 9562 §5.7: 48 bits of unix milliseconds, then version 7, then 12 random
// bits (the high half); then variant 0b10 and 62 random bits (the low half).
// The timestamp is therefore ENTIRELY in the half this file discards, and
// saying so with the code rather than in a comment is why the whole value is
// built: the id we keep is 62 bits of entropy under two fixed variant bits, and
// a reader who assumed it was time-ordered would be wrong.
struct uuidv7 {
	std::uint64_t high = 0;
	std::uint64_t low = 0;
};

[[nodiscard]] uuidv7 generate_uuidv7() noexcept {
	std::uint64_t entropy[2] = {0, 0};
	random_bytes(entropy, sizeof(entropy));

	struct ::timespec now {};
	::clock_gettime(CLOCK_REALTIME, &now);
	const std::uint64_t millis =
		(static_cast<std::uint64_t>(now.tv_sec) * 1000ull
		 + static_cast<std::uint64_t>(now.tv_nsec) / 1000000ull)
		& 0x0000FFFFFFFFFFFFull;

	uuidv7 out;
	out.high = (millis << 16)                       // unix_ts_ms
	           | (std::uint64_t{0x7} << 12)         // ver
	           | (entropy[0] & 0x0FFFull);          // rand_a
	out.low = (entropy[1] & ~(std::uint64_t{0x3} << 62)) | (std::uint64_t{0x2} << 62);
	return out;
}

// The injected clock (#196), and the flag that says whether there is one. Not
// atomic and not a member: it is test-only, it is read wherever `add` reads the
// rest of its state, and a shipping build never writes it.
bool g_now_overridden = false;
std::uint64_t g_now_override = 0;

[[nodiscard]] std::uint64_t unix_now() noexcept {
	if (g_now_overridden)
		return g_now_override;
	return static_cast<std::uint64_t>(std::time(nullptr));
}

// ---------------------------------------------------------------------------
// The data directory
// ---------------------------------------------------------------------------

// `mkdir -p`, with the leaf at `leaf_mode` and every parent at 0755.
//
// THE LEAF IS 0700 AND THE PARENTS ARE NOT, and that is deliberate rather than
// sloppy: `~/.local/share` is a directory the whole desktop shares and creating
// it 0700 on a machine that did not have one would be this shell deciding
// something for every other program. `~/.local/share/lesh` is ours alone, holds
// every command the user has typed, and is 0700 (ADR-0010 §Placement).
[[nodiscard]] bool make_directories(std::string_view path, ::mode_t leaf_mode) noexcept {
	if (path.empty() || path.size() >= PATH_MAX)
		return false;

	// A trailing slash would otherwise make the LEAF a parent - the loop below
	// would never see a component whose end is the end of the string - and the
	// directory holding every command the user has typed would come out 0755.
	std::string_view trimmed{path};
	while (trimmed.size() > 1 && trimmed.back() == '/')
		trimmed.remove_suffix(1);

	// One stack buffer, cut at each slash in turn: `mkdir` wants a C string
	// and every prefix of the path is one, given a NUL where the slash was.
	char built[PATH_MAX];
	std::memcpy(built, trimmed.data(), trimmed.size());
	built[trimmed.size()] = '\0';
	std::size_t at = 0;
	while (at < trimmed.size()) {
		const std::size_t slash = trimmed.find('/', at);
		const std::size_t end = slash == std::string_view::npos ? trimmed.size() : slash;
		at = end + 1;
		// A leading '/' makes the first component empty; so does a doubled
		// slash. Neither is a directory to create.
		const std::string_view prefix = trimmed.substr(0, end);
		if (prefix.empty() || prefix == "/")
			continue;
		const char saved = built[end];
		built[end] = '\0';
		const bool leaf = end == trimmed.size();
		const bool made = ::mkdir(built, leaf ? leaf_mode : 0755) == 0 || errno == EEXIST;
		built[end] = saved;
		if (!made)
			return false;
	}

	// EEXIST above says something is there; this says it is a directory we can
	// use. A regular file called `lesh` where the data directory belongs is the
	// case that would otherwise be discovered by `open` failing three times.
	struct ::stat info {};
	return ::stat(built, &info) == 0 && S_ISDIR(info.st_mode);
}

// ---------------------------------------------------------------------------
// The per-walk dedup set
// ---------------------------------------------------------------------------

// How many times a `seen_commands` had to grow, process-wide. See
// `history::scratch_growths` for why this exists. Plain, not atomic: one
// thread (ADR-0011).
std::size_t g_scratch_growths = 0;

} // namespace

// The command lines a walk has already yielded.
//
// GENERATION-STAMPED, WHICH IS THE WHOLE TRICK. Clearing a hash table between
// walks would be a memset of the whole table on a path that runs per keystroke;
// bumping an integer is not. A slot whose stamp is not the current generation
// is empty, whatever it holds - including the dangling pointer a previous walk
// left in it, which is never read because the stamp says the slot is free.
//
// OPEN ADDRESSING with linear probing and a power-of-two mask, kept at or below
// half load. It grows on demand and never shrinks, which is what makes the
// SECOND walk allocate nothing at all.
//
// A SLOT IS 24 BYTES (#350 stage 5): a 32-bit generation, the low 32 bits of
// `tl::hash_bytes`, and the command's pointer and length. A walk over a 100k
// history grows this to 256 Ki slots, so the slot's size is the walk's RSS; it
// was 32.
class store::seen_commands {
public:
	// Starts a walk. O(1), and the reason this class exists - except once in
	// four billion walks, when the 32-bit stamp wraps and every slot is cleared.
	void begin() noexcept {
		if (++_generation == 0) {
			for (slot& one : _slots)
				one.generation = 0;
			_generation = 1;
		}
		_live = 0;
	}

	// True when `cmd` had not been seen in this walk - i.e. when the caller
	// should yield it. Borrows `cmd` for the rest of the walk.
	[[nodiscard]] bool insert(std::string_view cmd) {
		if (_slots.empty() || (_live + 1) * 2 > _slots.size())
			grow();

		// tl::hash_bytes, not the FNV-1a byte loop this was (#350 stage 4): a
		// dedup key compared in full on a match, so what it has to be is cheap.
		const auto hash = static_cast<std::uint32_t>(tl::hash_bytes(cmd));
		const std::size_t mask = _slots.size() - 1;
		std::size_t at = static_cast<std::size_t>(hash) & mask;
		while (true) {
			slot& one = _slots[at];
			if (one.generation != _generation) {
				one = slot{_generation, hash, cmd.data(), cmd.size()};
				++_live;
				return true;
			}
			if (one.hash == hash && std::string_view{one.data, one.size} == cmd)
				return false;
			at = (at + 1) & mask;
		}
	}

private:
	struct slot {
		std::uint32_t generation = 0;
		std::uint32_t hash = 0;
		const char* data = nullptr;
		std::size_t size = 0;
	};

	void grow() {
		// 256 slots is 128 entries before the first growth, which covers every
		// walk the autosuggester makes (it stops at the first strict extension)
		// and most of what a search does. A history in the tens of thousands
		// pays a handful of doublings ONCE per table and then never again.
		const std::size_t wanted = _slots.empty() ? 256 : _slots.size() * 2;
		tl::vector<slot> fresh;
		fresh.resize(wanted);
		const std::size_t mask = wanted - 1;
		for (const slot& one : _slots) {
			if (one.generation != _generation)
				continue;
			std::size_t at = static_cast<std::size_t>(one.hash) & mask;
			while (fresh[at].generation == _generation)
				at = (at + 1) & mask;
			fresh[at] = one;
		}
		_slots.swap(fresh);
		++g_scratch_growths;
	}

	tl::vector<slot> _slots;
	std::size_t _live = 0;
	// Starts at 1 on the first `begin`, so that a value-initialised slot
	// (generation 0) is free.
	std::uint32_t _generation = 0;
};

namespace {

// Borrows the store's table, or brings its own if a walk is already using it.
//
// AN OVERLAPPING WALK IS NOT A THING THAT HAPPENS TODAY - the searcher's sink
// does not walk history, and the two reactors that do never hold a walk across
// each other's slices - but the failure if one ever did would be silent and
// would look like a dedup bug three layers away. A few lines here instead.
template <typename Table>
class seen_scope {
public:
	seen_scope(Table*& shared, bool& in_use) : _in_use(in_use) {
		if (!in_use) {
			in_use = true;
			_owns_shared = true;
			if (shared == nullptr)
				shared = tl::make<Table>();
			_set = shared;
		} else {
			_own = tl::make<Table>();
			_set = _own;
		}
		_set->begin();
	}

	~seen_scope() {
		if (_owns_shared)
			_in_use = false;
		tl::destroy(_own);
	}

	seen_scope(const seen_scope&) = delete;
	seen_scope& operator=(const seen_scope&) = delete;

	[[nodiscard]] Table& operator*() const noexcept { return *_set; }

private:
	bool& _in_use;
	Table* _set = nullptr;
	Table* _own = nullptr;
	bool _owns_shared = false;
};

} // namespace

// ---------------------------------------------------------------------------
// The tiers a view pins (#350 stage 5)
// ---------------------------------------------------------------------------

// OTHER sessions' log frames, in APPEND ORDER (oldest first; the walk runs it
// backwards), this session's own frames left out because the own tiers hold
// them. A tail read APPENDS to the current tier - a view counted the rows it
// saw, so it never sees the new ones - and a re-read starts a new tier.
struct store::log_tier {
	struct row {
		std::string_view cmd;
		std::string_view cwd;
		std::uint64_t when = 0;
		std::uint64_t session_id = 0;
		std::int32_t exit_code = 0;
		std::uint32_t runs = 1;
		std::int64_t duration_ms = -1;
	};
	tl::vector<row> rows;
	tl::stable_bytes bytes;
	std::size_t pins = 0;
	bool retired = false;
};

// The mapping. A view outliving a reload keeps the pages it points into alive
// by its pin.
struct store::blob_tier {
	mapped_blob blob;
	std::size_t pins = 0;
	bool retired = false;
};

namespace {

// THE OWNERSHIP RULE, in three verbs. A view PINS each tier it names; the store
// RETIRES a tier when it stops being current; a retired tier with no pin left
// is freed, by whichever of the two happened last. Plain counts: one thread.
template <typename Tier>
void pin(Tier* tier) noexcept {
	if (tier != nullptr)
		++tier->pins;
}

template <typename Tier>
void release(Tier* tier) noexcept {
	if (tier != nullptr && --tier->pins == 0 && tier->retired)
		tl::destroy(tier);
}

template <typename Tier>
void retire(Tier* tier) noexcept {
	if (tier == nullptr)
		return;
	tier->retired = true;
	if (tier->pins == 0)
		tl::destroy(tier);
}

} // namespace

// A view and its pins, for exactly as long as a walk or a cursor reads it.
class store::pinned_view {
public:
	pinned_view(const store& owner, const view& taken) noexcept : _owner(&owner), _view(taken) {
		pin(_view.logged);
		pin(_view.blob);
		++_owner->_readers;
	}

	~pinned_view() {
		release(_view.logged);
		release(_view.blob);
		--_owner->_readers;
	}

	pinned_view(const pinned_view&) = delete;
	pinned_view& operator=(const pinned_view&) = delete;

	[[nodiscard]] const view& get() const noexcept { return _view; }

private:
	const store* _owner;
	view _view;
};

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

// A vacuum between two of its steps, and what it borrows.
struct store::stepped_vacuum {
	tl::vector<record> session;
	vacuum_run run;
	bool over = false;

	stepped_vacuum(tl::vector<record>&& items, const vacuum_request& request)
		: session(std::move(items)), run(request) {}
};

// NOTHING IS ALLOCATED HERE. The empty view - generation 0, no rows, no tiers -
// is a value, so `for_each_newest_first` is callable the instant this object
// exists without a heap block for it, and a shell that never records a command
// never allocates for its history.
store::store() : _session_id(generate_uuidv7().low) {}

store::~store() {
	// One that was under way loses nothing: its frames are in the log.
	drop_vacuum();
	// THE CONTRACT (store.h): a store outlives its walks and cursors. The tiers
	// would survive a cursor that broke it, and the rows it reads would not.
	LESH_ASSERT(_readers == 0);
	release(_view.logged);
	release(_view.blob);
	retire(_logged);
	retire(_blob);
	tl::destroy(_seen);
	// ADR-0007. The mapping goes with its tier; this is the descriptor the
	// appender writes through, which is ours alone.
	if (_log_fd >= 0)
		::close(_log_fd);
	if (_log_read_fd >= 0)
		::close(_log_read_fd);
}

std::size_t store::scratch_growths() noexcept { return g_scratch_growths; }

// ---------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------

std::optional<tl::string> store::default_data_directory() {
	if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && xdg[0] == '/')
		return tl::concat(xdg, "/lesh");
	if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0')
		return tl::concat(home, "/.local/share/lesh");
	return std::nullopt;
}

std::optional<tl::string> store::data_directory(std::string_view lesh_histdir) {
	if (!lesh_histdir.empty() && lesh_histdir.front() == '/')
		return tl::string{lesh_histdir};
	return default_data_directory();
}

open_report store::open(std::string_view directory) {
	open_report out;
	settle_vacuum();
	_vacuum_owed = false;
	++_layout;   // other files, another order (#378)
	_rows_in_blob = 0;

	// A SECOND `open` REPLACES THE FIRST, descriptor and all - `$LESH_HISTDIR`
	// re-targeting does exactly this (#262). A leaked fd per re-target is the
	// kind of thing ADR-0007's count-at-exit would find long after the change
	// that caused it.
	if (_log_fd >= 0) {
		::close(_log_fd);
		_log_fd = -1;
	}
	if (_log_read_fd >= 0) {
		::close(_log_read_fd);
		_log_read_fd = -1;
	}
	_watch.close();
	// A reload owed to the file the PREVIOUS `open` mapped is not owed to this
	// one: `map_tier1` below re-establishes both the mapping and its id.
	_reload_needed = false;

	if (!make_directories(directory, 0700)) {
		out.directory_unusable = true;
		return out;
	}

	_data_path = tl::concat(directory, "/history.data");
	_log_path = tl::concat(directory, "/history.new.log");

	// --- Remoteness, BEFORE anything opens or locks (#195) -------------------
	//
	// ADR-0010: "Never lock and never mmap when the data dir is remote." Both
	// halves are decided here, once, because a directory does not change
	// filesystems under a running shell - and because the lock verbs take a
	// descriptor and no path, so the answer has to be somewhere they can see it.
	_remote = is_remote(directory);
	set_data_directory_remote(_remote);
	out.directory_remote = _remote;

	// --- Tier 1 -------------------------------------------------------------
	out.tier1_mapped = map_tier1() == blob_status::ok;
	out.tier1_untouchable = _tier1_untouchable;
	out.tier1_corrupt = _tier1_corrupt;

	// --- Tier 2, write --------------------------------------------------------
	//
	// BEFORE THE READ since #248: the read side is a descriptor the watch is
	// registered on, so the file has to exist - and a first run creates it here.
	_log_fd = ::open(_log_path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
	out.log_writable = _log_fd >= 0;

	// --- The directory watch (#195, fish #3565) -------------------------------
	//
	// After the log has been created, so that this session's own two files are
	// already there and the first notification is somebody else's. A failure is
	// a degradation `open_report` names and nothing more.
	const c_path watched{directory};
	out.watching = _watch.open() && _watch.add_directory(watched.c_str());
	if (!out.watching)
		_watch.close();  // a watch with nothing in it would only be a descriptor to poll

	// --- Tier 2, read, and the log's watch (#248) -----------------------------
	reread_log();
	out.log_frames = _log_frames;
	out.log_discarded_bytes = _log_discarded_bytes;
	out.log_watched = _log_watched;

	publish();
	return out;
}

// ---------------------------------------------------------------------------
// Tier 1's mapping
// ---------------------------------------------------------------------------

// Tier 1, opened and verified, with the two policy flags latched and the id
// cached.
//
// SHARED BY `open`, BY THE VACUUM'S REMAP AND BY THE WATCH'S RELOAD, which is
// the whole reason it is a function: a rewrite has to map its own output, a
// sibling's rewrite has to be noticed, and mapping through a second copy of
// these four cases is how the three would drift.
blob_status store::map_tier1() {
	// THE ID FIRST. See `_data_id`'s declaration: taking it before the open is
	// what makes a race here cost a wasted remap rather than a permanently stale
	// mapping.
	_data_id = file_id_of_path(_data_path);

	blob_tier* const mapped = tl::make<blob_tier>();
	// THE ONE BRANCH IN THE WHOLE SUBSYSTEM ON WHERE THE FILE LIVES (fish PR
	// #5097). Everything downstream - the view, the merge walk, the searcher -
	// reads `records()` and cannot tell which of these ran.
	const blob_status status =
		_remote ? mapped->blob.open_copied(_data_path) : mapped->blob.open(_data_path);

	// BOTH POLICY FLAGS ARE RE-DERIVED HERE AND NOWHERE ELSE, and they are
	// cleared before the switch rather than accumulated. `reload_tier1` runs
	// this again over DIFFERENT BYTES (#195), and a flag left standing from the
	// file we used to have would have `may_rewrite_tier1()` answering about a
	// file that no longer exists - which is exactly the case #194's rebuild
	// policy turns on.
	//
	// THE OLD MAPPING IS RETIRED, NOT UNMAPPED: a view that still names it - a
	// walk suspended in a fiber, a held Up - keeps it by its pin.
	_tier1_untouchable = false;
	_tier1_corrupt = false;
	retire(_blob);
	_blob = nullptr;
	switch (status) {
	case blob_status::ok:
		// Read-only from here on: a view hands this to walks, and nothing above
		// this line will ever call a non-const member on it again.
		_blob = mapped;
		break;
	case blob_status::io_error:
		// A missing file is a first run and not a problem (`blob.h` says so in
		// as many words). Any other errno costs Tier 1 and nothing else: the
		// session runs on the log plus memory, exactly as it does before the
		// first vacuum has ever written a blob.
		break;
	case blob_status::unknown_identifier:
		// ADR-0010: NEVER DESTROY IT. A future lesh's file, or somebody else's.
		_tier1_untouchable = true;
		warn_once("is not a lesh history file",
		          "this session's history is the append log and these commands "
		          "only, and the file will not be rewritten");
		break;
	case blob_status::corrupt:
		// Ours, and the Verifier refused it. #194's decision (`vacuum.h`): the
		// next vacuum moves it aside and rebuilds, so this is a delay and not
		// the permanent loss of Tier 1 that refusing forever would be. NOT
		// untouchable - that flag is the unknown identifier alone.
		_tier1_corrupt = true;
		warn_once("did not verify",
		          "it will be renamed aside and rebuilt at the next vacuum, and "
		          "until then this session's history is the append log and "
		          "these commands only");
		break;
	}
	if (_blob != mapped)
		tl::destroy(mapped);
	return status;
}

// THE LOG'S READ SIDE (#248). At `open` this is the whole read, and after a
// vacuum - ours, or a sibling's noticed by the watch - it is the re-read: the
// frames the log held are in the blob now, and what is left (or what siblings
// appended since) is all the log tier is.
void store::reread_log() {
	if (_log_read_fd >= 0) {
		// Closing it is also what takes its kqueue registration away (a knote
		// dies with its descriptor); inotify's is by name and is replaced below.
		::close(_log_read_fd);
		_log_read_fd = -1;
	}
	_log_read_id = k_invalid_file_id;
	_log_read_offset = 0;
	_log_watched = false;
	_log_frames = 0;
	_log_discarded_bytes = 0;
	// A NEW TIER, the old one retired: views that counted its rows keep them.
	// The new one is made by the first frame `read_log_tail` keeps.
	retire(_logged);
	_logged = nullptr;
	++_log_rereads;
	if (_log_path.empty())
		return;

	_log_read_fd = ::open(_log_path.c_str(), O_RDONLY | O_CLOEXEC);
	if (_log_read_fd < 0)
		return;
	_log_read_id = file_id_of_fd(_log_read_fd);
	// A refusal (remote directory, no watches left) is the degradation
	// `open_report::log_watched` names: the frames still arrive at a vacuum.
	_log_watched = _watch.is_open() && _watch.add_file(_log_read_fd, _log_path.c_str());
	(void)read_log_tail();
}

bool store::read_log_tail() {
	if (_log_read_fd < 0)
		return false;
	const file_id_t now = file_id_of_fd(_log_read_fd);
	if (now == k_invalid_file_id || now.size <= _log_read_offset)
		return false;

	// THE TAIL AND NOTHING BEFORE IT. The log holds the frames since the last
	// vacuum, and a sibling's append is one of them - reading the whole file per
	// append would be the per-command I/O ADR-0010 exists to remove.
	tl::vector<std::byte>& bytes = _log_scratch;
	bytes.resize(static_cast<std::size_t>(now.size) - _log_read_offset);
	std::size_t filled = 0;
	while (filled < bytes.size()) {
		const ::ssize_t got =
			::pread(_log_read_fd, bytes.data() + filled, bytes.size() - filled,
			        static_cast<::off_t>(_log_read_offset + filled));
		if (got < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (got == 0)
			break;
		filled += static_cast<std::size_t>(got);
	}
	bytes.truncate(filled);
	_log_bytes_read += filled;

	// APPENDED TO THE CURRENT TIER, copied into its own bytes: the scratch is
	// reused by the next read. A view taken before this read counted fewer rows
	// and never sees these.
	bool grew = false;
	const log_scan scan = for_each(
		std::span<const std::byte>{bytes.data(), bytes.size()}, [this, &grew](const record& one) {
			// OUR OWN FRAMES ARE ALREADY RANKED: the own tiers hold every item
			// this session wrote, so a copy here would only be deduplicated away.
			if (one.session_id == _session_id)
				return;
			if (_logged == nullptr)
				_logged = tl::make<log_tier>();
			_logged->rows.push_back(log_tier::row{
				.cmd = _logged->bytes.keep(as_text(one.cmd)),
				.cwd = _logged->bytes.keep(as_text(one.cwd)),
				.when = one.when,
				.session_id = one.session_id,
				.exit_code = one.exit_code,
				.runs = one.runs,
				.duration_ms = one.duration_ms,
			});
			grew = true;
		});
	// PAST WHOLE FRAMES ONLY. A torn tail is an append still landing (or one a
	// crash cut short); it is re-read from its first byte next time.
	_log_read_offset += filled - scan.tail_bytes;
	_log_frames += scan.frames;
	_log_discarded_bytes += scan.discarded_bytes - scan.tail_bytes;
	return grew;
}

bool store::refresh_log() {
	if (_log_path.empty())
		return false;
	// ONE `stat` OF THE PATH, which answers all three questions: was it replaced
	// (inode), truncated (smaller than what we took) or appended to (larger).
	const file_id_t at_path = file_id_of_path(_log_path);
	if (at_path == k_invalid_file_id)
		return false;  // gone; the next append's O_CREAT brings it back, and wakes us
	if (_log_read_fd < 0 || at_path.device != _log_read_id.device
	    || at_path.inode != _log_read_id.inode || at_path.size < _log_read_offset) {
		reread_log();
		return true;
	}
	if (at_path.size == _log_read_offset)
		return false;  // THE NO-CHANGE DRAIN: nothing allocated, nothing published
	return read_log_tail();
}

void store::reload_tier1() {
	// CLEARED FIRST, unconditionally. A reload that failed - the file is gone
	// again, or the new one does not verify - has still incorporated everything
	// there was to incorporate, and leaving the flag up would re-run it on every
	// `publish` for the rest of the session.
	_reload_needed = false;
	if (_data_path.empty())
		return;
	++_reloads;
	map_tier1();
	// AND THE LOG IS RE-READ (#248, which was "a different feature" here
	// before). A `history.data` that changed is a vacuum, and a vacuum truncates
	// the log it merged - possibly with a sibling's frames appended since, which
	// a tail read from the old offset would miss had they outgrown it.
	reread_log();
}

void store::note_tier1_identity() {
	// PLAIN `==` AND NOT `file_id_equal`, and the difference is the point. The
	// helper refuses to call two failed `stat`s a match, which is what a TOCTOU
	// check needs; here two failures mean "there was no `history.data` before
	// and there is none now", which is a first run and is emphatically not a
	// change to reload for.
	if (file_id_of_path(_data_path) == _data_id)
		return;
	_reload_needed = true;
	// A sibling's vacuum: the rows whose frames were in the log are in its file.
	_rows_in_blob = _first_unwritten < _new_items.size() ? _new_items[_first_unwritten] : _rows.size();
}

void store::incorporate_external_changes() {
	if (!_reload_needed)
		return;
	// `publish` is what consumes the flag - see its declaration.
	publish();
}

void store::drain_watch() {
	// CONSUME FIRST, whatever we decide afterwards. An undrained notification
	// leaves the descriptor readable and turns the loop's `poll` into a spin.
	if (_watch.drain() == 0)
		return;
	// Our own rename: the vacuum's last step reads both files anew.
	if (_vacuum != nullptr && _vacuum->run.result().status == vacuum_status::renamed)
		return;
	note_tier1_identity();
	// The log (#248). Not when a reload is owed: `reload_tier1` re-reads it
	// from zero anyway, and reading the tail first would be reading it twice.
	if (!_reload_needed && refresh_log()) {
		publish();
		return;
	}
	// STRAIGHT AWAY, on this thread, rather than at the next mutation. A session
	// that only reads has no next mutation - that IS fish #3565 - so the whole
	// point of the watch is that the new view is up before the next keystroke
	// asks for one.
	incorporate_external_changes();
}

void store::warn_once(const char* what, const char* consequence) {
	if (_warned)
		return;
	_warned = true;
	++_warnings;
	// STDERR, AND ONLY WHERE A LINE IS ALLOWED. #98 forbids a diagnostic
	// written over a live edit line; the session opens the history as idle work
	// after the first prompt (#356) and repaints the frame below a warning.
	// Once, because the condition does not change for the life of the process
	// and a shell that said it every prompt would be a shell nobody could use.
	std::fprintf(stderr, "lesh: %s %s; %s\n", _data_path.c_str(), what, consequence);
}

// ---------------------------------------------------------------------------
// Recording
// ---------------------------------------------------------------------------

std::uint32_t store::add_row(const own_row& row) {
	_rows.push_back(row);
	return static_cast<std::uint32_t>(_rows.size() - 1);
}

add_status store::add(std::string_view cmd, std::string_view cwd, bool pending) {
	// A vacuum's rows are those of its first step, and no temp file lies about
	// while a command runs.
	settle_vacuum();

	// fish #6032. A blank line is not history in any shell, and the rule lives
	// here rather than at the call site so that the second call site cannot get
	// it wrong.
	if (cmd.find_first_not_of(" \t\n\v\f\r") == std::string_view::npos)
		return add_status::rejected;

	const std::uint64_t next = next_generation();

	// THE PREVIOUS EPHEMERAL ITEM, GONE. "Retrievable until the next add"
	// (ADR-0010) is exactly this line: a leading-space command can be recalled
	// with the up-arrow right after it runs, and stops existing the moment
	// another command is entered. A REJECTED add is not an add, which is why
	// this is below the check above. Gone from the NEXT view: its row is
	// stamped, and a walk already holding the current view still has it.
	while (!_new_items.empty() && _rows[_new_items.back()].mode == persist_mode::ephemeral) {
		_rows[_new_items.back()].dead = next;
		_new_items.pop_back();
		// A text leaving, which a kept index cannot see by reading what is new.
		++_layout;
		if (_first_unwritten > _new_items.size())
			_first_unwritten = _new_items.size();
	}

	// fish's rule, unconditionally, and it is a LITERAL SPACE - not any
	// whitespace. A tab-indented command line is history; the space is the
	// gesture users have been taught means "do not remember this".
	// `SAVEHIST=0` (#262) picks `memory` for the rest: remembered, never written.
	const persist_mode mode = cmd.front() == ' ' ? persist_mode::ephemeral
	                          : _memory_only     ? persist_mode::memory
	                                             : persist_mode::disk;

	// ADJACENT DUPLICATE (fish `history_item_t::merge`): same text, same persist
	// mode, so the item already at the back takes the newer timestamp instead of
	// a second item being appended.
	if (!_new_items.empty()) {
		const own_row back = _rows[_new_items.back()];
		if (back.cmd == cmd && back.mode == mode) {
			// A NEW ROW IN ITS PLACE, the old one stamped dead from the next
			// view: a walk reading the current view keeps the old timestamp and
			// directory. The command's bytes are shared - they are the same
			// bytes, and nothing ever edits them.
			own_row merged = back;
			merged.when = std::max(back.when, unix_now());
			// THE NEWER CWD, because the merged item is the newer run: it is
			// about to be written again with the newer timestamp, and a record
			// whose `when` and `cwd` came from different runs would be a record
			// that never happened.
			merged.cwd = _own_bytes.keep(cwd);
			merged.pending = pending;
			// One run more than whatever of the old row is in no frame.
			merged.runs = back.runs + (back.runs != UINT32_MAX);
			merged.born = pending ? k_never : next;
			merged.dead = k_never;
			_rows[_new_items.back()].dead = next;
			_new_items.back() = add_row(merged);
			// AND THE CURSOR REWINDS TO IT (fish `history_impl_t::add`), so the
			// newer timestamp actually reaches the log. Without this the merge
			// would be invisible on disk and the "keep the max timestamp" rule
			// would be a statement about memory only.
			if (_first_unwritten > _new_items.size() - 1)
				_first_unwritten = _new_items.size() - 1;
			publish();
			return add_status::merged;
		}
	}

	own_row fresh;
	fresh.cmd = _own_bytes.keep(cmd);
	fresh.cwd = _own_bytes.keep(cwd);
	fresh.when = unix_now();
	fresh.session_id = _session_id;
	fresh.mode = mode;
	fresh.pending = pending;
	fresh.born = pending ? k_never : next;
	_new_items.push_back(add_row(fresh));
	publish();
	return add_status::added;
}

bool store::replace_pending(std::string_view cmd) {
	if (_new_items.empty() || !_rows[_new_items.back()].pending ||
	    cmd.find_first_not_of(" \t\n\v\f\r") == std::string_view::npos)
		return false;
	// IN PLACE: a pending row is in no view, so nothing can be reading it.
	_rows[_new_items.back()].cmd = _own_bytes.keep(cmd);
	return true;
}

void store::resolve_pending(std::int32_t exit_code, std::int64_t duration_ms) {
	// The pending item is always the back: `add` puts it there and nothing adds
	// behind it. Nothing pending is not an error - a cancelled line never
	// reached `add`, and a second call has nothing left to do.
	if (_new_items.empty() || !_rows[_new_items.back()].pending)
		return;

	// IN PLACE, AND VISIBLE FROM THE NEXT VIEW ON. A pending row was in no
	// view (`born == k_never`), so a walk in flight - suspended in a fiber -
	// cannot be reading it; `born` makes the view `publish` builds below the
	// first one that has it.
	own_row& resolved = _rows[_new_items.back()];
	resolved.pending = false;
	resolved.exit_code = exit_code;
	resolved.duration_ms = duration_ms;
	resolved.born = next_generation();

	// THIS IS THE POINT THAT APPENDS THE FRAME (ADR-0010 §Recording). Before the
	// wait there was no exit code to write, and after the process dies there is
	// nobody to write it - so a command reaches the disk exactly once, here.
	const bool appended = resolved.mode == persist_mode::disk;
	(void)flush();
	publish();

	// AND THIS IS THE POINT THAT COUNTS IT (ADR-0010 §Vacuum: "every 25
	// appends"). Only a `disk` item is an append - an ephemeral one never
	// reaches the file, and counting it would make the cadence depend on how
	// many secrets the user typed. After `publish`, so that a vacuum that
	// crashes leaves a view describing the command that was just recorded.
	if (appended)
		maybe_vacuum();
	if (!_after_pending.empty()) [[unlikely]] {
		const tl::vector<waiting_line> lines = std::exchange(_after_pending, {});
		for (const waiting_line& one : lines)
			append(one.cmd.view(), one.cwd.view());
	}
}

void store::append(std::string_view cmd, std::string_view cwd) {
	if (!pending().empty()) {
		_after_pending.push_back({tl::small_string{cmd}, tl::small_string{cwd}});
		return;
	}
	if (add(cmd, cwd) != add_status::rejected)
		resolve_pending(0);
}

int store::open_locked_log() {
	if (_log_path.empty())
		return -1;

	// ADR-0010's loop, and fish's `save_internal_via_appending`: open the PATH,
	// lock what we got, and then ask whether the thing we locked is still the
	// thing at that path. A vacuum between the `open` and the `flock` would
	// otherwise have us appending, under a lock nobody else respects, to an
	// inode that has already been unlinked.
	//
	// 1024 TRIES, which is fish's `max_save_tries` order of magnitude and is a
	// bound rather than an expectation: the loop terminates on the first attempt
	// in every run that is not racing a vacuum in the same millisecond.
	constexpr int k_max_tries = 1024;
	for (int attempt = 0; attempt < k_max_tries; ++attempt) {
		// O_CREAT, unlike fish, because a vacuum here may have unlinked the log
		// after folding it into the blob - and a shell that then wrote through
		// its session-long descriptor would be writing into an orphan.
		const int fd =
			::open(_log_path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
		if (fd < 0)
			return -1;

		// UNLOCKED IS NOT A FAILURE (`locking.h`): the directory may be remote,
		// or the filesystem lockless. The append proceeds - the frame is one
		// `writev` and POSIX makes that atomic against other appenders.
		//
		// BUSY IS (#366): a sibling's vacuum holds the log while it truncates
		// what it merged, and an append landing between its size check and its
		// `ftruncate` would be cut away unmerged. The frames wait for the next
		// flush instead.
		if (lock_exclusive(fd, k_lock_wait_seconds) == lock_result::busy) {
			::close(fd);
			return k_log_busy;
		}

		if (file_id_equal(file_id_of_path(_log_path), file_id_of_fd(fd)))
			return fd;

		unlock(fd);
		::close(fd);
	}
	return -1;
}

bool store::flush() {
	// NOTHING TO WRITE MEANS NO SYSCALLS. `save()` and `resolve_pending` both
	// call this unconditionally, and without the early-out an `exit` typed at a
	// prompt would open and lock the log to write nothing.
	// The cursor's own item decides it: the loop below stops at the first
	// pending one, so if the item AT the cursor is pending (or there is none),
	// there is nothing behind it either.
	if (!waiting())
		return true;
	if (_gate != nullptr && !_gate(_gate_userdata))
		return false;  // the cursor stays, as below

	// THE APPEND-PATH IDENTITY CHECK (ADR-0010: "If the fd's id differs from the
	// cached id, another session vacuumed -> `reload_needed`"). One `stat` per
	// command line, on the path where a syscall is free - never per read, which
	// is the rule the whole two-tier design exists to keep.
	note_tier1_identity();

	// A FRESH, LOCKED DESCRIPTOR PER FLUSH, released by the close below. The
	// session's own `_log_fd` stays open as the answer to "is the log writable
	// at all" (`open_report::log_writable`, and the `_unwritable` accounting
	// below), and is the fallback when the dance could not be completed.
	const int locked_fd = open_locked_log();
	if (locked_fd == k_log_busy)
		return false;  // the cursor stays; the next command's flush writes them
	const int write_fd = locked_fd >= 0 ? locked_fd : _log_fd;

	bool complete = true;
	while (_first_unwritten < _new_items.size()) {
		own_row& one = _rows[_new_items[_first_unwritten]];
		// A pending item is not ours to write, and neither is anything behind
		// it: the cursor stops here and picks up at the next `resolve_pending`.
		if (one.pending)
			break;

		if (one.mode == persist_mode::disk) {
			if (write_fd < 0) {
				// NOWHERE TO WRITE, and the cursor advances anyway. Holding it
				// back would make every later command retry a write that cannot
				// succeed - there is no path in this milestone that opens a log
				// after `open` failed to - and `save()` would then walk the
				// whole session on the way out for nothing.
				++_unwritable;
				complete = false;
			} else {
				const record framed{
					.cmd = as_bytes(one.cmd),
					.when = one.when,
					.cwd = as_bytes(one.cwd),
					.exit_code = one.exit_code,
					.runs = one.runs,
					.session_id = one.session_id,
					.duration_ms = one.duration_ms,
				};
				if (_appender.append(write_fd, framed) == append_status::ok) {
					one.runs = 0;
				} else {
					// A full disk, or a frame that will not fit a u32 length.
					// Counted and stepped over for the reason above; `log.h` is
					// explicit that a short write must NOT be finished with a
					// second one, and a retry next command would be exactly
					// that with a sibling shell's frame possibly in between.
					++_unwritable;
					complete = false;
				}
			}
		}
		// `memory` and `ephemeral` items step the cursor without being written,
		// which is the whole of what those modes mean on this path.
		++_first_unwritten;
	}

	if (locked_fd >= 0) {
		// The close would release the lock on its own; the explicit `unlock`
		// says so at the point a reader is looking, and costs one syscall on a
		// path that just did four.
		unlock(locked_fd);
		::close(locked_fd);
	}
	return complete;
}

void store::write_waiting() {
	(void)flush();
	publish();
	(void)step_vacuum();
}

bool store::save() {
	// THE ANSWER IS ABOUT THE SESSION AND NOT ABOUT THIS CALL. `flush` reports
	// what it could not write NOW, but an item dropped three commands ago is
	// just as absent from the file, and "did the history get saved" is the only
	// question a caller on the way out is actually asking.
	//
	// AND NO VACUUM. ADR-0010: "`save()` on interactive exit flushes unwritten
	// items to the log and does not vacuum." The rewrite - the LRU dedup, the
	// 256 Ki cap, the temp-and-`rename` - is #194, and `may_rewrite_tier1()` is
	// the one question this milestone answers on its behalf.
	//
	// A BUSY LOG (#366) gets a few more budgets here and not more: this is the
	// last chance, and the shell is exiting, not drawing a prompt. Items still
	// behind the cursor after that are as absent as a dropped one.
	(void)flush();
	for (int retry = 0; retry < 3 && waiting(); ++retry)
		(void)flush();
	return !waiting() && _unwritable == 0;
}

// ---------------------------------------------------------------------------
// The vacuum (ADR-0010 §Vacuum)
// ---------------------------------------------------------------------------

void store::maybe_vacuum() {
	// No directory, no files, nothing to compact. A memory-only history - what
	// `vared` and most of the suite get - never reaches the rest of this, and
	// neither does one whose owner turned the periodic rewrite off.
	if (_data_path.empty() || !_automatic_vacuum)
		return;

	// fish `save_unless_disabled`: THE FIRST COUNTDOWN IS RANDOM in
	// `[0, k_vacuum_frequency)` and every later one is the full period. A fixed
	// start would mean a shell used for twenty commands and closed never
	// vacuums at all - which is most shells - and the log would grow forever on
	// exactly the machines nobody notices.
	if (_vacuum_countdown < 0) {
		std::uint64_t seed = 0;
		random_bytes(&seed, sizeof(seed));
		_vacuum_countdown =
			static_cast<int>(seed % static_cast<std::uint64_t>(k_vacuum_frequency));
	}
	if (_vacuum_countdown > 0) {
		--_vacuum_countdown;
		return;
	}

	// One less than the period, because this call IS the first of the next
	// twenty-five. fish's `countdown = kVacuumFrequency` followed by its
	// unconditional `countdown--` says the same thing in two statements.
	_vacuum_countdown = k_vacuum_frequency - 1;
	if (_vacuum_in_steps)
		_vacuum_owed = true;
	else
		(void)vacuum_now();
}

vacuum_result store::vacuum_now(std::span<const record> imported) {
	settle_vacuum();
	_vacuum_owed = false;
	if (_data_path.empty()) {
		++_vacuums;
		return vacuum_result{.status = vacuum_status::refused};
	}
	begin_vacuum(imported);
	while (!_vacuum->run.step()) {
	}
	return finish_vacuum();
}

bool store::step_vacuum() {
	if (_vacuum == nullptr) {
		if (!_vacuum_owed || (_gate != nullptr && !_gate(_gate_userdata)))
			return false;
		_vacuum_owed = false;
		// `SAVEHIST=0` since it was owed: the file is left as it is, and not
		// rewritten to hold nothing.
		if (_memory_only)
			return false;
		if (_gate != nullptr) {
			(void)vacuum_now();
			return true;
		}
		begin_vacuum({});
	}
	// The bookkeeping is a step of its own, after the directory's sync.
	if (_vacuum->over)
		(void)finish_vacuum();
	else
		_vacuum->over = _vacuum->run.step();
	return true;
}

void store::settle_vacuum() {
	if (_vacuum == nullptr)
		return;
	if (_vacuum->run.result().status == vacuum_status::renamed) {
		// The file is in place, and whether it is on the disk was not asked yet: the
		// log stays, as after a sync that failed.
		(void)finish_vacuum();
		return;
	}
	drop_vacuum();
	_vacuum_owed = true;
}

void store::drop_vacuum() noexcept {
	tl::destroy(_vacuum);
	_vacuum = nullptr;
}

void store::begin_vacuum(std::span<const record> imported) {
	++_vacuums;
	// EVERY RESOLVED, WRITABLE ITEM - see `vacuum_request::session` for why the
	// unwritten ones alone are not enough. The spans borrow the rows' bytes,
	// which never move.
	tl::vector<record> session;
	session.reserve(_new_items.size());
	for (const std::uint32_t id : _new_items) {
		const own_row& one = _rows[id];
		if (one.pending || one.mode != persist_mode::disk)
			continue;
		session.push_back(record{
			.cmd = as_bytes(one.cmd),
			.when = one.when,
			.cwd = as_bytes(one.cwd),
			.exit_code = one.exit_code,
			.runs = one.runs,
			.session_id = one.session_id,
			.duration_ms = one.duration_ms,
		});
	}

	// The array stays where it is when the vector moves.
	const std::span<const record> items{session.data(), session.size()};
	_vacuum = tl::make<stepped_vacuum>(std::move(session), vacuum_request{
		.data_path = _data_path,
		.log_path = _log_path,
		.session = items,
		// Interleaved by its own timestamps, not fed as the newest source.
		.imported = imported,
		.policy = may_rewrite_tier1() ? tier1_policy::rewritable
		                              : tier1_policy::untouchable,
		// `k_history_save_max` unless a test lowered it (#196).
		.cap = _vacuum_cap,
		.on_step = _vacuum_hook,
	});
}

vacuum_result store::finish_vacuum() {
	const vacuum_result done = _vacuum->run.result();
	drop_vacuum();

	switch (done.status) {
	case vacuum_status::refused:
		// Not ours. Nothing was touched and nothing is owed.
		return done;
	case vacuum_status::gave_up:
		// ADR-0010 step 3: "on give-up, do not drop data: fall back to plain
		// append". IN A TWO-TIER DESIGN THAT IS THE TIER 2 APPEND, and `flush`
		// is it - so the fallback is to make sure everything unwritten is in
		// the log and to try the rewrite again in another period. There is
		// nothing to append to `history.data`; it is a blob, not a log.
		(void)flush();
		return done;
	case vacuum_status::renamed:
		break;
	}

	// --- Everything below happens ONLY after a successful rename -------------

	// THE LOG, AND ONLY IF IT IS STILL WHAT THE VACUUM MERGED. A sibling shell
	// that appended a frame after the vacuum read the log would have that frame
	// truncated away without it ever having reached the blob - the one path in
	// this design that could lose a resolved command. Leaving the log alone
	// instead costs duplicates, which the merge walk hides and the next vacuum
	// removes. `vacuum_result::log_merged` carries the bytes.
	//
	// THE CHECK AND THE TRUNCATION ARE ONE STEP UNDER THE LOG'S LOCK (#366),
	// the lock every append takes on its own descriptor of the same file: an
	// append can no longer land between the size and the `ftruncate`. A busy
	// lock skips the truncation, which is the duplicates case above. The size
	// is asked first, so that a log that grew is not read again.
	//
	// AND ONLY WHEN THE RENAME IS ON THE DISK (#476): a power cut could undo it and
	// keep the truncation.
	const lock_result log_lock = done.directory_synced && _log_fd >= 0 ? lock_exclusive(_log_fd, k_lock_wait_seconds)
	                                          : lock_result::busy;
	if (log_lock != lock_result::busy) {
		const file_id_t now = file_id_of_path(_log_path);
		if (file_id_equal(now, file_id_of_fd(_log_fd)) && now.size == done.log_merged.size()
		    && file_holds(_log_path, {done.log_merged.data(), done.log_merged.size()})) {
			(void)::ftruncate(_log_fd, 0);
			// FRAMES OF ANOTHER VERSION GO BACK, verbatim and in order: this
			// build skipped them, so the blob does not hold them, and the
			// truncation alone would have an older lesh erase a newer one's
			// commands. One `O_APPEND` write, as every frame is written.
			if (!done.foreign_frames.empty()) {
				::ssize_t written = -1;
				do {
					written = ::write(_log_fd, done.foreign_frames.data(),
					                  done.foreign_frames.size());
				} while (written == -1 && errno == EINTR);
			}
		}
		if (log_lock == lock_result::held)
			unlock(_log_fd);
	}

	// THE CURSOR AND THE ITEMS (ADR-0010 as amended by #193): a successful
	// vacuum clears `new_items` in the same `publish()` that maps the new blob,
	// which is legal because `session_id` and not `new_items` tells own items
	// from foreign ones.
	//
	// A FILTER AND NOT A TRUNCATION, though, because "written" is not the same
	// as "in the blob": a `memory` item advanced the cursor without being
	// written anywhere, and dropping it here would be forgetting it. A pending
	// item is behind the cursor by construction and is kept for the same
	// reason.
	//
	// AND THE ITEMS THAT LEAVE GO TO THE OWN ARCHIVE (#248), not away: in the
	// blob they would rank by recency among every session's, and the owner's
	// order puts this session's first. Leaving is a stamp on the row - the
	// archive is the rows stamped, newest first - so this is O(new_items) every
	// `k_vacuum_frequency` commands and never touches a row a view reads.
	const std::uint64_t next = next_generation();
	std::size_t kept = 0;
	std::size_t cursor = 0;
	for (std::size_t at = 0; at < _new_items.size(); ++at) {
		const std::uint32_t id = _new_items[at];
		own_row& one = _rows[id];
		const bool below_cursor = at < _first_unwritten;
		// Counted by the file now, the ones that still wait for the log too.
		if (!one.pending)
			one.runs = 0;
		if (below_cursor && !one.pending && one.mode == persist_mode::disk) {
			one.archived = next;
			continue;
		}
		_new_items[kept++] = id;
		if (below_cursor)
			++cursor;
	}
	_new_items.truncate(kept);
	_first_unwritten = cursor;
	// The merge took every resolved item, a dead row's runs with them.
	_rows_in_blob = _rows.size() - (!_rows.empty() && _rows.back().pending ? 1 : 0);
	// Rows moving into the archive tier: a rebuild for a kept index (#378),
	// whatever the remap below does.
	++_layout;

	// THE REMAP. #195 owns the flag - its directory watch is the other thing
	// that sets it - and here the reload happens in the same call, because a
	// writer that did not map its own output would keep serving the history it
	// replaced.
	_reload_needed = true;
	(void)map_tier1();
	reread_log();
	_reload_needed = false;

	publish();
	if (_vacuum_hook)
		_vacuum_hook(vacuum_step::published);
	return done;
}

// ---------------------------------------------------------------------------
// The snapshot view
// ---------------------------------------------------------------------------

void store::publish() {
	// THE RELOAD, CONSUMED HERE AND NOWHERE ELSE (#195). Every route to a stale
	// mapping - the watch's drain, the append path's id check - sets one flag,
	// and the one place that builds a view is the one place that clears it.
	if (_reload_needed)
		reload_tier1();

	// O(1), and that is the point of stage 5: a generation, two sizes and two
	// pins. Pending rows are left out by their `born` stamp, not by a copy.
	view fresh;
	fresh.generation = next_generation();
	fresh.own_end = _rows.size();
	fresh.logged = _logged;
	fresh.logged_end = _logged != nullptr ? _logged->rows.size() : 0;
	fresh.blob = _blob;
	// A kept index (#378) cannot fold in another session's frames or a new
	// mapping; it rebuilds when this moves. The old tiers are still pinned by
	// `_view` here, so a new tier cannot have an old one's address.
	if (fresh.logged != _view.logged || fresh.logged_end != _view.logged_end
	    || fresh.blob != _view.blob)
		++_layout;
	pin(fresh.logged);
	pin(fresh.blob);
	release(_view.logged);
	release(_view.blob);
	_view = fresh;
}

// ---------------------------------------------------------------------------
// The merge walk
// ---------------------------------------------------------------------------

// ONE STEP OF THE WALK, AND THE ORDER LIVES HERE (#253). The callback walk
// below and the held cursor Up reads both step through this, so "own first,
// then the archive, then the siblings' log, then the blob" is written once and
// Up cannot disagree with the autosuggester about which entry is newer.
//
// A position is a tier and an index into it; a step is a switch and an index
// bump on top of the hash the dedup was already paying.
//
// THE OWN ROWS ARE READ THROUGH THE STORE, BY INDEX, every step: the array may
// grow under a walk suspended in a fiber, and a row pointer kept across a step
// would dangle. What a step hands out is views of bytes, which never move.
struct store::walker {
	enum class tier : std::uint8_t { own, archive, logged, blob, done };

	const store& owner;
	const view& over;
	seen_commands& seen;
	tier at = tier::own;
	std::size_t index = over.own_end;

	// The next entry in the owner's order (#248), deduplicated on `cmd`; false
	// once every tier is exhausted.
	// ALWAYS INLINED into the callback walk, the autosuggester's hot path:
	// inlined, the position stays in registers across the loop.
	[[gnu::always_inline]] bool next(merged_entry& out) {
		const std::uint64_t generation = over.generation;
		while (true) {
			switch (at) {
			case tier::own:
				// 1. THIS SESSION, newest first. First because of the tie-break:
				//    "on equal `when`, own `session_id` wins" (ADR-0010 §Read
				//    path) is not a comparison anywhere, it is this ordering. An
				//    own item is seen before any copy of it, so the dedup keeps
				//    the own one. A row is in this tier when the view's
				//    generation sees it and has not seen it archived.
				while (index > 0) {
					const own_row& one = owner._rows[--index];
					if (one.born > generation || one.dead <= generation
					    || one.archived <= generation)
						continue;
					if (yield(one, out))
						return true;
				}
				at = tier::archive;
				index = over.own_end;
				continue;
			case tier::archive:
				// 1b. THIS SESSION'S ARCHIVE (#248): what our own vacuums moved
				//     into the blob, newest first, and still ranked as ours.
				//     Uniformly older than the tier above, so the own tiers
				//     together are newest first.
				while (index > 0) {
					const own_row& one = owner._rows[--index];
					if (one.archived > generation || one.dead <= generation)
						continue;
					if (yield(one, out))
						return true;
				}
				at = tier::logged;
				index = 0;
				continue;
			case tier::logged:
				// 2. THE LOG, newest first: every other session's frames since
				//    the last vacuum, a sibling's live append included (#248).
				//    Stored in append order, walked backwards. Newer than
				//    anything in the blob below it, so a concatenation and not a
				//    merge sort is still the right shape.
				while (index < over.logged_end) {
					const log_tier::row& one = over.logged->rows[over.logged_end - 1 - index++];
					if (!seen.insert(one.cmd))
						continue;
					out.what = record{
						.cmd = as_bytes(one.cmd),
						.when = one.when,
						.cwd = as_bytes(one.cwd),
						.exit_code = one.exit_code,
						.runs = one.runs,
						.session_id = one.session_id,
						.duration_ms = one.duration_ms,
					};
					out.from = merged_entry::origin::log;
					return true;
				}
				at = tier::blob;
				index = 0;
				continue;
			case tier::blob:
				// 3. THE MAPPING, which is already newest first because the
				//    format says so. Pointer arithmetic and no copies -
				//    `records()` yields spans into the pages, and this adds a
				//    hash and a compare per entry.
				//    The tightest loop of the four, and the one a miss runs 100k
				//    times: the index lives in a register until something is
				//    yielded.
				if (over.blob != nullptr) {
					const record_range records = over.blob->blob.records();
					const std::size_t count = records.size();
					std::size_t at_record = index;
					while (at_record < count) {
						const record one = records[at_record++];
						if (!seen.insert(as_text(one.cmd)))
							continue;
						index = at_record;
						out.what = one;
						out.from = merged_entry::origin::blob;
						return true;
					}
				}
				at = tier::done;
				continue;
			case tier::done:
				return false;
			}
		}
	}

private:
	bool yield(const own_row& one, merged_entry& out) {
		if (!seen.insert(one.cmd))
			return false;
		out.what = record{
			.cmd = as_bytes(one.cmd),
			.when = one.when,
			.cwd = as_bytes(one.cwd),
			.exit_code = one.exit_code,
			.session_id = one.session_id,
			.duration_ms = one.duration_ms,
		};
		out.from = merged_entry::origin::session;
		return true;
	}
};

void store::for_each_merged_newest_first(tl::function_ref<bool(const merged_entry&)> fn) const {
	// ONCE, AT THE TOP, and pinned. Everything below reads a generation of the
	// rows nothing will edit and two tiers the store will not free while this
	// walk holds them - a mutation in a fiber between two entries builds a new
	// view, and this one is untouched by it.
	const pinned_view taken{*this, _view};
	const seen_scope<seen_commands> seen{_seen, _seen_in_use};
	walker walk{*this, taken.get(), *seen};
	merged_entry yielding;
	while (walk.next(yielding))
		if (!fn(yielding))
			return;
}

void store::for_each_newest_first(tl::function_ref<bool(std::string_view)> fn) const {
	// The same walk with the text alone - and written out rather than wrapped
	// around the one above, so an entry costs ONE indirect call (the searcher's
	// sink) where it used to cost two nested `std::function` calls.
	const pinned_view taken{*this, _view};
	const seen_scope<seen_commands> seen{_seen, _seen_in_use};
	walker walk{*this, taken.get(), *seen};
	merged_entry yielding;
	while (walk.next(yielding))
		if (!fn(as_text(yielding.what.cmd)))
			return;
}

// `walker`'s tiers in `walker`'s order. Written out because the blob's loop, the
// one a miss runs to its end, then reads a record's command and nothing else.
bool store::for_each_with_prefix(std::string_view prefix,
                                 tl::function_ref<bool(std::string_view)> fn,
                                 tl::function_ref<bool()> cancelled) const {
	const pinned_view taken{*this, _view};
	const view& over = taken.get();
	std::size_t examined = 0;
	bool stopped = false;
	// Whether the walk ends here.
	const auto done = [&](std::string_view cmd) {
		if ((examined++ & (history_search::poll_every - 1)) == 0 && cancelled()) {
			stopped = true;
			return true;
		}
		return cmd.starts_with(prefix) && !fn(cmd);
	};
	// By index and through the store: the rows may move while `cancelled` lets
	// others run.
	for (const bool archived : {false, true})
		for (std::size_t at = over.own_end; at > 0; --at) {
			const own_row& one = _rows[at - 1];
			if (one.born > over.generation || one.dead <= over.generation
			    || (one.archived <= over.generation) != archived)
				continue;
			if (done(one.cmd))
				return !stopped;
		}
	for (std::size_t at = over.logged_end; at > 0; --at)
		if (done(over.logged->rows[at - 1].cmd))
			return !stopped;
	if (over.blob != nullptr) {
		const record_range records = over.blob->blob.records();
		for (std::size_t at = 0; at < records.size(); ++at)
			if (done(as_text(records.command(at))))
				return !stopped;
	}
	return true;
}

// A walk that outlives the call that started it (#253): Up's.
//
// It holds everything the walk reads - the view and its pins, so a vacuum or a
// sibling's append that publishes a newer view leaves this one exactly as it
// was, and its own dedup set, because the store's is borrowed by whichever
// walk is running NOW and this one runs a step at a time, across slices in
// which the autosuggester runs walks of its own.
class store::held_cursor final : public history_cursor {
public:
	held_cursor(const store& owner, const view& taken)
		: _taken(owner, taken), _walk{owner, _taken.get(), _seen} {
		_seen.begin();
	}

	bool next(std::string_view& entry) override {
		if (!_walk.next(_scratch))
			return false;
		entry = as_text(_scratch.what.cmd);
		return true;
	}

	// #251's step: the record's `cwd`, and "own" as the merge walk ranks it -
	// the session tier and its archive - so the picker's session filter is the
	// same set Up ranks first, never a scan of `session_id`.
	bool next_item(item& entry) override {
		if (!_walk.next(_scratch))
			return false;
		entry.text = as_text(_scratch.what.cmd);
		entry.cwd = as_text(_scratch.what.cwd);
		entry.own = _scratch.from == merged_entry::origin::session;
		entry.when = _scratch.what.when;
		entry.exit_code = _scratch.what.exit_code;
		entry.duration_ms = _scratch.what.duration_ms;
		return true;
	}

private:
	// Declared in the order they are built: the walker borrows both.
	pinned_view _taken;
	seen_commands _seen;
	walker _walk;
	merged_entry _scratch;
};

tl::unique<history_cursor> store::open_cursor() const {
	return tl::make_unique<held_cursor>(*this, _view);
}

history_source::extent store::about_how_much() const {
	if (_view.blob == nullptr)
		return {};
	return extent{_view.blob->blob.records().size(), _view.blob->blob.size_bytes()};
}

// The rows a view can see are below `own_end`; a pending row is always the
// back and is in no view yet, so the position stops short of it and the next
// question, after `resolve_pending`, reads it.
history_source::revision store::revision_now() const {
	std::size_t own = _view.own_end;
	if (own > 0 && _rows[own - 1].pending)
		--own;
	return revision{_layout, own};
}

std::uint64_t store::own_since(std::uint64_t from,
                               tl::function_ref<void(const history_cursor::item&)> fn) const {
	const std::uint64_t generation = _view.generation;
	const std::uint64_t end = revision_now().own;
	for (std::uint64_t at = from; at < end; ++at) {
		const own_row& one = _rows[at];
		// A row merged into a newer one is dead; the newer one is further on.
		if (one.born > generation || one.dead <= generation || one.archived <= generation)
			continue;
		fn(history_cursor::item{one.cmd, one.cwd, true, one.when, one.exit_code, one.duration_ms});
	}
	return end < from ? from : end;
}

class store::uses_cursor final : public history_cursor {
public:
	uses_cursor(const store& owner, const uses_mark& from, const uses_mark& to, bool same_log)
		: _owner(owner), _taken(owner, owner._view), _row(from.own), _row_end(to.own),
		  _in_blob(!from.begun && owner._view.blob != nullptr ? owner._rows_in_blob : 0),
		  _logged(same_log ? from.logged : 0), _all(!from.begun), _same_log(same_log),
		  _newer_than(from.when) {}

	bool next(std::string_view& entry) override {
		item one;
		if (!next_item(one))
			return false;
		entry = one.text;
		return true;
	}

	bool next_item(item& entry) override {
		const view& over = _taken.get();
		while (_row < _row_end) {
			const std::uint64_t at = _row++;
			const own_row& one = _owner._rows[at];
			if (one.mode == persist_mode::ephemeral || one.born > over.generation)
				continue;
			if (at < _in_blob && one.mode == persist_mode::disk)
				continue;  // in the count of a record below
			entry = {one.cmd, one.cwd, true, one.when, one.exit_code, one.duration_ms};
			return true;
		}
		while (_logged < over.logged_end) {
			const log_tier::row& one = over.logged->rows[_logged++];
			if (!_same_log && !_all && one.when <= _newer_than)
				continue;
			entry = {one.cmd, one.cwd, false, one.when, one.exit_code, one.duration_ms, one.runs};
			return true;
		}
		if (_same_log || over.blob == nullptr)
			return false;
		const record_range records = over.blob->blob.records();
		while (_record < records.size()) {
			const record one = records[_record++];
			if (!_all && one.when <= _newer_than)
				return false;  // newest first: the rest are covered
			if (!_all && one.session_id == _owner._session_id)
				continue;  // a row of ours, counted above
			entry = {as_text(one.cmd), as_text(one.cwd), false, one.when, one.exit_code,
			         one.duration_ms, _all ? one.runs : 1};
			return true;
		}
		return false;
	}

private:
	const store& _owner;
	pinned_view _taken;
	std::uint64_t _row;
	std::uint64_t _row_end;
	std::uint64_t _in_blob;
	std::uint64_t _logged;
	std::size_t _record = 0;
	bool _all;
	bool _same_log;
	std::uint64_t _newer_than;
};

tl::unique<history_cursor> store::open_uses(uses_mark& mark) const {
	const uses_mark from = mark;
	const bool same_log = from.begun && from.log == _log_rereads;
	mark.begun = true;
	mark.own = std::max(from.own, revision_now().own);
	mark.log = _log_rereads;
	mark.logged = _view.logged_end;
	for (std::size_t i = same_log ? from.logged : 0; i < _view.logged_end; ++i)
		mark.when = std::max(mark.when, _view.logged->rows[i].when);
	if (!same_log && _view.blob != nullptr)
		if (const record_range records = _view.blob->blob.records(); records.size() != 0)
			mark.when = std::max(mark.when, records[0].when);
	if (same_log && mark.own == from.own && mark.logged == from.logged)
		return nullptr;
	return tl::make_unique<uses_cursor>(*this, from, mark, same_log);
}

// ---------------------------------------------------------------------------
// The clock, for tests only (#196)
// ---------------------------------------------------------------------------

namespace test_hooks {

void set_now_override(std::uint64_t seconds) noexcept {
	g_now_overridden = true;
	g_now_override = seconds;
}

void clear_now_override() noexcept {
	g_now_overridden = false;
	g_now_override = 0;
}

} // namespace test_hooks

} // namespace lesh::ui::history
