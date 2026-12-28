#pragma once

// THE DIRECTORY CACHE (#249): the `$PATH` directories and the directories Tab
// lists, read once and kept until a `file_watch` says their entries changed.
//
// WHAT IT REPLACES. Before this, every Tab on a command prefix ran `readdir`
// over every `$PATH` directory and `stat`ed every regular file and link in them
// (~2,200 entries on a 35-element PATH), and every keystroke's highlight asked
// "is `gi` a command" with one `stat` per `$PATH` directory until a hit - all
// 35 for a name that is still being typed. A path Tab re-read its directory
// every time. Now each directory is read once, sorted, and asked by binary
// search; the `stat` an entry's kind needs is taken once per entry and kept.
//
// TWO WATCHES, ONE PER SIDE. `file_watch::drain` answers kinds and never which
// directory, so every listing a watch covers is invalidated together. The PATH
// side (`$PATH`'s directories) and the LISTING side (the working directory and
// whatever else Tab walks) churn at very different rates: a build in the working
// directory writes entries all the time, a `$PATH` directory changes when
// something is installed. Sharing one instance would make every `make` in the
// working directory throw away and re-read ~35 directories on the next
// keystroke; two instances keep the two apart for the price of one descriptor.
// Not one per directory: that is 35+ kqueues/inotify instances (Linux defaults
// to 128 per user) to save a re-read of a side that rarely changes.
//
// DRAINED ON USE, NOT A LOOP TOPIC - #247's git cache's argument, and it holds
// here for the same reason: nothing is repainted while the prompt is idle, so a
// wake would buy nothing. The next highlight or Tab drains first (one
// `kevent64`/`read` that finds nothing) and then answers. The topic's four slots
// stay free for a consumer that needs waking.
//
// ESTABLISH, THEN READ. A directory is added to its watch BEFORE it is read, so
// a change that lands between the two is either in the read or in the next
// drain - never in neither.
//
// WHAT IS NOT CACHED, and is read exactly as before. A RELATIVE directory on
// `$PATH` (`.`, an empty element, `bin`, a literal `~/x`) - its meaning moves
// with the working directory. A directory no watch can be established for: a
// network filesystem (`file_watch` refuses them, because a watch there would not
// hear another host), no instance left, `allow_watch(false)`. A directory with
// more entries than `kMaxRows`, or one that would take the cache past
// `kMaxTotalRows`. A `$PATH` element that does not exist is remembered as absent
// until the next command boundary rather than probed on every keystroke.
//
// THE KIND OF AN ENTRY - directory, symlink, executable - is a `stat` that
// `d_type` cannot always answer, and a watch on a directory does not hear a
// `chmod` on a file in it. So the kind is resolved lazily, once, and kept for one
// COMMAND EPOCH: `command_boundary()` (called by the session after every command
// it runs) makes every kept kind stale, so `chmod +x x; ./x<Tab>` in this shell
// sees the new mode. A `chmod` from another terminal is seen at this shell's next
// command, or when the directory's entries next change - zsh's command table and
// fish's cache are staler than that.
//
// NOT THE COMMAND HASH TABLE. `hash -r` empties the runtime's table
// (`runtime/command_hash.h`, #254); what it would have to flush here - kinds
// that could be stale - every command boundary already flushes, `hash -r`
// included.
//
// RE-TARGETED BY VALUE, NOT BY SIGNAL. `$PATH` is passed in on every call and
// compared with the value the PATH side was built for (one `memcmp`); a
// different value - an assignment, `export PATH=...`, a function's `local PATH`
// that has since been restored - drops the side and rebuilds it lazily. A
// relative listing remembers the working directory's device and inode and is
// dropped when a later Tab finds them changed (`cd`).
//
// NO ALLOCATION ON A HIT. A lookup is a drain, a compare and binary searches over
// storage the cache owns; `listing` hands back views.
//
// ONE THREAD (ADR-0011): the highlighter's slice and the completer's action both
// run on the loop's thread, so the cache is a plain object behind a pointer.

#include <cstddef>
#include <cstdint>
#include <optional>
#include "leshtl/heap.h"
#include <string_view>
#include <sys/types.h>

#include "substrate/file_watch.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

namespace lesh::ui {

class slow_paths;

// What an entry IS, resolved the way `ls -F` would: a symlink is followed for
// the other two.
enum entry_kind : std::uint8_t {
	entry_directory = 1u << 0,
	entry_executable = 1u << 1,  // a regular file `access(X_OK)` allows
	entry_symlink = 1u << 2,
	entry_unsaid = 1u << 3,  // there was no time to ask (#477)
};

// One directory's entries, sorted by name. `.` and `..` are never in it.
class directory_listing {
public:
	struct row {
		std::uint32_t offset = 0;  // into the name arena
		std::uint16_t length = 0;
		std::uint8_t type = 0;     // `d_type`, DT_UNKNOWN where it said nothing
		// The resolved `entry_kind` bits, valid while `epoch` is the cache's.
		mutable std::uint8_t kind = 0;
		mutable std::uint32_t epoch = 0;
	};

	[[nodiscard]] std::string_view name(const row& one) const noexcept {
		return std::string_view{_names.data() + one.offset, one.length};
	}
	[[nodiscard]] const row* begin() const noexcept { return _rows.data(); }
	[[nodiscard]] const row* end() const noexcept { return _rows.data() + _rows.size(); }
	[[nodiscard]] std::size_t size() const noexcept { return _rows.size(); }

	// The rows whose name starts with `prefix`, as [first, last).
	void with_prefix(std::string_view prefix, const row*& first, const row*& last) const noexcept;
	// The row named exactly `name`, or null.
	[[nodiscard]] const row* find(std::string_view name) const noexcept;

	// THE FOLDED SEARCH (#371): the rows whose name starts with `lowered` when
	// ASCII case is ignored. `lowered` holds no uppercase ASCII letter. Calls
	// `each(row)` for each, in no particular order. One binary search, as
	// `with_prefix` is: a listing with no uppercase name is searched as it is
	// sorted, and one with any keeps a second index of its rows sorted by
	// lowered name, built when it is read.
	template <typename Each>
	void with_folded_prefix(std::string_view lowered, Each&& each) const {
		if (_folded.empty()) {
			const row* first = nullptr;
			const row* last = nullptr;
			with_prefix(lowered, first, last);
			for (; first != last; ++first)
				each(*first);
			return;
		}
		const std::uint32_t* first = nullptr;
		const std::uint32_t* last = nullptr;
		folded_range(lowered, first, last);
		for (; first != last; ++first)
			each(_rows[*first]);
	}

	// The entry's `entry_kind` bits, `stat`ing it at most once per epoch. A link
	// that `slow_paths` does not let through is a link and nothing more.
	[[nodiscard]] std::uint8_t kind_of(const row& one) const noexcept;
	// WHO IS ABOUT TO ASK FOR MANY KINDS says for how many files first (#334): from
	// a quarter of the rows on, one read that answers for all costs less than asking for each.
	[[nodiscard]] bool wants_count() const noexcept;
	void expect(std::size_t files) const noexcept;
	// A regular file, from the listing alone: for who asks about directories only.
	[[nodiscard]] static bool is_file(const row& one) noexcept;

	// FROM A CHILD'S WORDS (#477): `names` is each name behind whatever path it was
	// found under, a NUL after each, and `kinds` a letter for each, as far as there
	// was time (`slow_paths`). `kind_of` then answers what was said.
	void told(std::string_view names, std::string_view kinds);

private:
	friend class directory_cache;

	// Reads `path` (empty is the working directory). False when it cannot be
	// opened. Keeps its capacity across reads. `with_kinds` when every kind will be
	// asked for: macOS says them with the names, in one read (#334).
	bool read(std::string_view path, bool with_kinds = false);
	void clear() noexcept;
	void release() noexcept;
	void sort();

	tl::small_string _path;  // as opened, with a trailing slash; for `stat`ing an entry
	tl::small_string _names;
	tl::vector<row> _rows;
	// Indices into `_rows` sorted by lowered name; empty when no name holds an
	// uppercase ASCII letter, because then `_rows` is already in that order.
	tl::vector<std::uint32_t> _folded;
	void folded_range(std::string_view lowered, const std::uint32_t*& first,
	                  const std::uint32_t*& last) const noexcept;
	void learn_kinds() const noexcept;
	[[nodiscard]] std::uint32_t epoch() const noexcept;
	mutable std::uint32_t _learned = 0;  // the epoch `learn_kinds` ran in
	const std::uint32_t* _epoch = nullptr;
	slow_paths* const* _slow = nullptr;  // the cache's
	bool _loaded = false;
	bool _told = false;
};

class directory_cache {
public:
	// A directory bigger than this is read every time, as it was before #249.
	static constexpr std::size_t kMaxRows = 1u << 16;
	// And the cache as a whole holds no more than this many entries.
	static constexpr std::size_t kMaxTotalRows = 1u << 18;
	// The listing side keeps this many directories; a ninth empties it.
	static constexpr std::size_t kMaxListings = 8;

	directory_cache() noexcept;
	~directory_cache();
	directory_cache(const directory_cache&) = delete;
	directory_cache& operator=(const directory_cache&) = delete;

	// A command ran: every kept kind is stale, and an absent `$PATH` directory is
	// worth looking for again.
	void command_boundary() noexcept { ++_epoch; }
	// The watched directories are copied into no child from here on: `file_watch`.
	void keep_from_children() noexcept {
		_path_watch.keep_from_children();
		_listing_watch.keep_from_children();
	}

	// Test seam (#247's): false is a cache that never establishes a watch, so
	// every call reads the way it did before #249 - what a network filesystem
	// gets.
	void allow_watch(bool allowed) noexcept;

	// WHAT MAY NOT ANSWER (#474), borrowed; null, and every file is asked. A
	// directory it does not call local is never kept or watched: a completion
	// asks it for the listing each time (#477).
	void set_slow(slow_paths* slow) noexcept { _slow = slow; }

	// --- The `$PATH` side --------------------------------------------------

	// Whether `name` is a regular file `exec` would run in some element of
	// `path` (the shell's `$PATH`, unsplit) - the highlighter's question.
	[[nodiscard]] bool path_has_command(std::string_view path, std::string_view name);
	// The same when the directories may be ones that do not answer (#462, #474):
	// those are asked only through `slow_paths`, and last. No value is "found
	// nowhere that was asked, and not everywhere was". Without `reads` - an
	// accepted line's last frame - no directory is opened or read either.
	[[nodiscard]] std::optional<bool> find_command(std::string_view path, std::string_view name,
	                                               bool reads);

	// Brings the PATH side up to `path` and drains its watch. Answers how many
	// distinct elements there are; `path_listing(i)` is each one's listing, null
	// when it cannot be read, and valid until the next call into the cache.
	[[nodiscard]] std::size_t sync_path(std::string_view path);
	[[nodiscard]] const directory_listing* path_listing(std::size_t index);
	// Whether every element of `path` answers without a directory read, right
	// now (#457): each one loaded and its watch quiet, or known absent.
	[[nodiscard]] bool path_held(std::string_view path);

	// THE WARM, IN STEPS (#356). The cold read - ~1.8 ms over a 27-element PATH,
	// against ~0.3 us warm - used to run at the command boundary, before the
	// prompt was drawn, so every prompt (the first one included) waited for it.
	// Now the boundary only OWES it (`owe_warm`), and the session pays it as idle
	// work on a fiber after the prompt is on the screen: `warm_step` reads at
	// most one directory and answers whether the warm is finished, so a key
	// typed meanwhile waits for one `readdir`, not for all of them.
	//
	// WHILE A WARM IS OWED THE CACHE IS COLD, AND COLD IS NOT WRONG. Tab asks
	// for listings and gets them, read on demand as before. The highlighter asks
	// about one name, and a directory the warm has not read yet answers it the
	// uncached way, one `stat` of `dir/name`, without being added to the watch
	// or read on the keystroke: the answer is the same, and the read stays the
	// warm's.
	void owe_warm() noexcept {
		_warm_owed = true;
		_warm_next = 0;
	}
	void cancel_warm() noexcept { _warm_owed = false; }
	[[nodiscard]] bool warm_owed() const noexcept { return _warm_owed; }
	// One step of the warm against `path`: settles elements until one directory
	// has been read, or the end. True when nothing is left owed.
	bool warm_step(std::string_view path);
	// The whole warm, now: every cacheable `$PATH` directory that is not loaded
	// is read. Nothing to do costs one compare and one drain.
	void warm_path(std::string_view path);

	// --- The listing side --------------------------------------------------

	// `directory`'s listing (empty is the working directory), null when it cannot
	// be read, or not yet (`slow_paths::pending`). Valid until the next call into
	// the cache. `with_kinds` as for a listing's `read`, should there be one.
	[[nodiscard]] const directory_listing* listing(std::string_view directory, bool with_kinds = false);
	// Whether `listing(directory)` answers without a directory read, right now
	// (#457).
	[[nodiscard]] bool listing_held(std::string_view directory);

	// --- What a test and the measurement read ------------------------------

	// Directory reads performed (`opendir`), cached or not.
	[[nodiscard]] std::size_t reads() const noexcept { return _reads; }
	// Watch instances opened, either side.
	[[nodiscard]] std::size_t watches_opened() const noexcept { return _watches_opened; }
	[[nodiscard]] bool path_watching() const noexcept { return _path_watch.is_open(); }
	[[nodiscard]] bool listing_watching() const noexcept { return _listing_watch.is_open(); }

private:
	enum class element_state : std::uint8_t {
		unestablished,  // not yet added to the watch
		watched,        // in the watch; `listing` is good while loaded
		absent,         // ENOENT at `absent_epoch`
		uncached,       // relative, or the watch refused it
	};

	struct path_element {
		tl::small_string directory;
		element_state state = element_state::unestablished;
		std::uint32_t absent_epoch = 0;
		directory_listing listing;
	};

	struct listing_slot {
		tl::small_string directory;
		bool relative = false;
		// Too big to keep, or unreadable: read every time, never re-added.
		bool uncached = false;
		directory_listing listing;
	};

	void retarget_path(std::string_view path);
	void drain_path() noexcept;
	void settle(path_element& one);
	void establish(path_element& one);
	// Brings the element up to date; whether its listing is one that is kept.
	bool keep(path_element& one);
	[[nodiscard]] bool open_watch(file_watch& watch);
	[[nodiscard]] bool load(directory_listing& listing, std::string_view directory, bool with_kinds = false);
	[[nodiscard]] bool fits(std::size_t more) const noexcept;
	void drain_listings() noexcept;
	void check_working_directory() noexcept;
	void drop_listings() noexcept;
	[[nodiscard]] const directory_listing* read_uncached(std::string_view directory, bool with_kinds = false);
	// The listing of one that `slow_paths` says may not answer.
	[[nodiscard]] const directory_listing* read_slow(std::string_view directory, bool named);

	// Whether `directory` is read without waiting.
	[[nodiscard]] bool local(std::string_view directory) const;
	[[nodiscard]] std::optional<bool> ask_command(const path_element& one,
	                                              const directory_listing::row* row,
	                                              std::string_view name, bool asks);

	std::uint32_t _epoch = 1;
	bool _watch_allowed = true;
	slow_paths* _slow = nullptr;

	file_watch _path_watch;
	tl::small_string _path_value;
	bool _path_known = false;
	tl::vector<tl::unique<path_element>> _path;
	// A warm is owed (#356), and the element it reads next.
	bool _warm_owed = false;
	std::size_t _warm_next = 0;

	file_watch _listing_watch;
	tl::vector<tl::unique<listing_slot>> _listings;
	dev_t _cwd_device = 0;
	ino_t _cwd_inode = 0;
	bool _cwd_known = false;

	// What an uncached read is read into: one at a time, capacity kept unless a
	// huge directory blew it up.
	directory_listing _scratch;

	std::size_t _reads = 0;
	std::size_t _watches_opened = 0;
};

} // namespace lesh::ui
