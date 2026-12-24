#include "ui/directory_cache.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/local_paths.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui {

namespace {

// Longer than any PATH_MAX this runs on. An entry whose full name would not fit
// is DECLINED - no kind bits - rather than truncated into a different file's
// name (`editor_host.cpp`'s rule).
constexpr std::size_t kPathBytes = 4096;

[[nodiscard]] bool is_absolute(std::string_view directory) noexcept {
	return !directory.empty() && directory.front() == '/';
}

[[nodiscard]] constexpr bool is_upper(char c) noexcept { return c >= 'A' && c <= 'Z'; }

[[nodiscard]] constexpr char lower(char c) noexcept {
	return is_upper(c) ? static_cast<char>(c - 'A' + 'a') : c;
}

// Byte order after lowering ASCII letters; ties broken by length.
[[nodiscard]] bool folded_less(std::string_view a, std::string_view b) noexcept {
	const std::size_t n = std::min(a.size(), b.size());
	for (std::size_t at = 0; at < n; ++at) {
		const auto x = static_cast<unsigned char>(lower(a[at]));
		const auto y = static_cast<unsigned char>(lower(b[at]));
		if (x != y)
			return x < y;
	}
	return a.size() < b.size();
}

[[nodiscard]] bool folded_starts_with(std::string_view name, std::string_view lowered) noexcept {
	if (name.size() < lowered.size())
		return false;
	for (std::size_t at = 0; at < lowered.size(); ++at)
		if (lower(name[at]) != lowered[at])
			return false;
	return true;
}

} // namespace

// ---------------------------------------------------------------------------
// One directory
// ---------------------------------------------------------------------------

bool directory_listing::read(std::string_view path) {
	clear();
	_path.assign(path);
	// `opendir` needs a NUL; `_path` is that copy, and it keeps its capacity.
	DIR* dir = ::opendir(_path.empty() ? "." : _path.c_str());
	if (dir == nullptr)
		return false;
	if (!_path.empty() && _path.back() != '/')
		_path.push_back('/');
	for (;;) {
		const dirent* found = ::readdir(dir);
		if (found == nullptr)
			break;
		const std::string_view name{found->d_name};
		// `.` and `..` are never candidates - see `posix_reader`.
		if (name == "." || name == ".." || name.size() > UINT16_MAX)
			continue;
		row one;
		one.offset = static_cast<std::uint32_t>(_names.size());
		one.length = static_cast<std::uint16_t>(name.size());
#ifdef DT_UNKNOWN
		one.type = found->d_type;
#endif
		_names.append(name);
		_rows.push_back(one);
	}
	::closedir(dir);
	const char* base = _names.data();
	std::sort(_rows.begin(), _rows.end(), [base](const row& a, const row& b) {
		return std::string_view{base + a.offset, a.length}
		       < std::string_view{base + b.offset, b.length};
	});
	// THE FOLDED INDEX (#371), only for a listing that needs one.
	if (std::any_of(_names.begin(), _names.end(), is_upper)) {
		_folded.resize(_rows.size());
		for (std::uint32_t at = 0; at < _folded.size(); ++at)
			_folded[at] = at;
		const row* rows = _rows.data();
		std::sort(_folded.begin(), _folded.end(), [base, rows](std::uint32_t a, std::uint32_t b) {
			return folded_less(std::string_view{base + rows[a].offset, rows[a].length},
			                   std::string_view{base + rows[b].offset, rows[b].length});
		});
	}
	_loaded = true;
	return true;
}

void directory_listing::folded_range(std::string_view lowered, const std::uint32_t*& first,
                                     const std::uint32_t*& last) const noexcept {
	const char* base = _names.data();
	const row* rows = _rows.data();
	const auto name_at = [base, rows](std::uint32_t at) {
		return std::string_view{base + rows[at].offset, rows[at].length};
	};
	first = std::lower_bound(_folded.data(), _folded.data() + _folded.size(), lowered,
	                         [&](std::uint32_t at, std::string_view p) {
		                         return folded_less(name_at(at), p);
	                         });
	last = first;
	const std::uint32_t* const end = _folded.data() + _folded.size();
	while (last != end && folded_starts_with(name_at(*last), lowered))
		++last;
}

void directory_listing::clear() noexcept {
	_names.clear();
	_rows.clear();
	_folded.clear();
	_loaded = false;
}

void directory_listing::release() noexcept {
	tl::small_string{}.swap(_names);
	tl::vector<row>{}.swap(_rows);
	tl::vector<std::uint32_t>{}.swap(_folded);
	_loaded = false;
}

void directory_listing::with_prefix(std::string_view prefix, const row*& first,
                                    const row*& last) const noexcept {
	const char* base = _names.data();
	first = std::lower_bound(begin(), end(), prefix, [base](const row& a, std::string_view p) {
		return std::string_view{base + a.offset, a.length} < p;
	});
	last = first;
	while (last != end() && name(*last).substr(0, prefix.size()) == prefix)
		++last;
}

const directory_listing::row* directory_listing::find(std::string_view wanted) const noexcept {
	const char* base = _names.data();
	const row* at = std::lower_bound(begin(), end(), wanted, [base](const row& a, std::string_view p) {
		return std::string_view{base + a.offset, a.length} < p;
	});
	return (at != end() && name(*at) == wanted) ? at : nullptr;
}

std::uint8_t directory_listing::kind_of(const row& one) const noexcept {
	if (_epoch != nullptr && one.epoch == *_epoch)
		return one.kind;
	std::uint8_t kind = 0;
	// `d_type` WHERE IT IS TRUSTWORTHY, `stat` where it is not - the rule and the
	// syscalls are `posix_reader::classify`'s, so a cached kind is the one an
	// uncached Tab would have computed at the same moment.
#ifdef DT_UNKNOWN
	if (one.type == DT_LNK)
		kind |= entry_symlink;
	const bool decided = one.type == DT_DIR
	                     || (one.type != DT_UNKNOWN && one.type != DT_LNK && one.type != DT_REG);
	if (one.type == DT_DIR)
		kind |= entry_directory;
#else
	const bool decided = false;
#endif
	if (!decided && _path.size() + one.length < kPathBytes) {
		char full[kPathBytes];
		std::memcpy(full, _path.data(), _path.size());
		std::memcpy(full + _path.size(), _names.data() + one.offset, one.length);
		full[_path.size() + one.length] = '\0';
		struct ::stat info {};
		if (::stat(full, &info) == 0) {
			if (S_ISDIR(info.st_mode))
				kind |= entry_directory;
			else if (S_ISREG(info.st_mode) && ::access(full, X_OK) == 0)
				kind |= entry_executable;
		}
	}
	one.kind = kind;
	if (_epoch != nullptr)
		one.epoch = *_epoch;
	return kind;
}

// ---------------------------------------------------------------------------
// The cache
// ---------------------------------------------------------------------------

directory_cache::directory_cache() noexcept { _scratch._epoch = nullptr; }

directory_cache::~directory_cache() = default;

void directory_cache::allow_watch(bool allowed) noexcept {
	_watch_allowed = allowed;
	_path_watch.close();
	_path.clear();
	_path_known = false;
	drop_listings();
}

bool directory_cache::open_watch(file_watch& watch) {
	if (!_watch_allowed)
		return false;
	if (watch.is_open())
		return true;
	if (!watch.open())
		return false;
	++_watches_opened;
	return true;
}

bool directory_cache::fits(std::size_t more) const noexcept {
	if (more > kMaxRows)
		return false;
	std::size_t total = more;
	for (const auto& one : _path)
		if (one->listing._loaded)
			total += one->listing.size();
	for (const auto& one : _listings)
		if (one->listing._loaded)
			total += one->listing.size();
	return total <= kMaxTotalRows;
}

bool directory_cache::load(directory_listing& listing, std::string_view directory) {
	++_reads;
	if (!listing.read(directory))
		return false;
	// Measured against everything ELSE that is loaded.
	listing._loaded = false;
	if (!fits(listing.size())) {
		listing.release();
		return false;
	}
	listing._loaded = true;
	return true;
}

const directory_listing* directory_cache::read_uncached(std::string_view directory) {
	if (_scratch._rows.capacity() > kMaxRows)
		_scratch.release();
	++_reads;
	if (!_scratch.read(directory))
		return nullptr;
	return &_scratch;
}

// --- The `$PATH` side -------------------------------------------------------

void directory_cache::retarget_path(std::string_view path) {
	_path_watch.close();
	_path.clear();
	_path_value.assign(path);
	_path_known = true;
	_warm_next = 0;
	// POSIX 2.6's split, as `shell_state_knowledge::split_path` makes it: an empty
	// element is the working directory. A repeated element is walked once.
	for (std::size_t at = 0;;) {
		const std::size_t colon = path.find(':', at);
		std::string_view element = colon == std::string_view::npos ? path.substr(at)
		                                                           : path.substr(at, colon - at);
		if (element.empty())
			element = std::string_view{"."};
		const bool seen = std::any_of(_path.begin(), _path.end(), [element](const auto& one) {
			return one->directory == element;
		});
		if (!seen) {
			auto one = tl::make_unique<path_element>();
			one->directory.assign(element);
			one->listing._epoch = &_epoch;
			_path.push_back(std::move(one));
		}
		if (colon == std::string_view::npos)
			break;
		at = colon + 1;
	}
}

void directory_cache::drain_path() noexcept {
	if (!_path_watch.is_open())
		return;
	const unsigned fired = _path_watch.drain();
	if (fired == 0)
		return;
	// A directory replaced or removed is not the vnode the watch holds any more,
	// so the whole watch is rebuilt; entries alone only need re-reading.
	const bool rebuild = (fired & watch_identity) != 0;
	if (rebuild)
		_path_watch.close();
	for (auto& one : _path) {
		if (one->state != element_state::watched)
			continue;
		one->listing.clear();
		if (rebuild)
			one->state = element_state::unestablished;
	}
}

void directory_cache::settle(path_element& one) {
	// Absent at an earlier epoch: a command has run since, and may have made it.
	if (one.state == element_state::absent && one.absent_epoch != _epoch)
		one.state = element_state::unestablished;
	if (one.state == element_state::unestablished)
		establish(one);
}

void directory_cache::establish(path_element& one) {
	if (!is_absolute(one.directory) || !open_watch(_path_watch)) {
		one.state = element_state::uncached;
		return;
	}
	if (_path_watch.add_directory(one.directory.c_str())) {
		one.state = element_state::watched;
		return;
	}
	const int why = _path_watch.error();
	if (why == ENOENT || why == ENOTDIR) {
		one.state = element_state::absent;
		one.absent_epoch = _epoch;
	} else {
		one.state = element_state::uncached;
	}
}

std::size_t directory_cache::sync_path(std::string_view path) {
	if (!_path_known || path != _path_value)
		retarget_path(path);
	drain_path();
	return _path.size();
}

const directory_listing* directory_cache::path_listing(std::size_t index) {
	if (index >= _path.size())
		return nullptr;
	path_element& one = *_path[index];
	settle(one);
	switch (one.state) {
		case element_state::watched:
			if (one.listing._loaded)
				return &one.listing;
			if (load(one.listing, one.directory))
				return &one.listing;
			// Unreadable or too big to keep: it stays in the watch, harmlessly,
			// and is read every time from here on.
			one.state = element_state::uncached;
			return read_uncached(one.directory);
		case element_state::uncached:
			return read_uncached(one.directory);
		case element_state::absent:
		case element_state::unestablished:
			break;
	}
	return nullptr;
}

bool directory_cache::path_held(std::string_view path) {
	(void)sync_path(path);
	return std::all_of(_path.begin(), _path.end(), [this](const auto& one) {
		return (one->state == element_state::watched && one->listing._loaded)
		       || (one->state == element_state::absent && one->absent_epoch == _epoch);
	});
}

bool directory_cache::warm_step(std::string_view path) {
	if (!_warm_owed)
		return true;
	// Re-synced every step: between two steps a keystroke may have drained the
	// watch, and an assignment may have re-targeted the side, which rewinds
	// `_warm_next`.
	const std::size_t count = sync_path(path);
	while (_warm_next < count) {
		path_element& one = *_path[_warm_next++];
		settle(one);
		if (one.state != element_state::watched || one.listing._loaded)
			continue;
		if (!load(one.listing, one.directory))
			one.state = element_state::uncached;
		if (_warm_next < count)
			return false;
	}
	_warm_owed = false;
	return true;
}

void directory_cache::warm_path(std::string_view path) {
	owe_warm();
	while (!warm_step(path)) {
	}
}

namespace {

// The uncached answer: one `stat` of `dir/name`, not a readdir of a directory
// nothing will remember.
[[nodiscard]] std::string_view joined(std::string_view directory, std::string_view name,
                                      char (&full)[kPathBytes]) noexcept {
	if (directory.size() + 1 + name.size() >= kPathBytes)
		return {};
	std::memcpy(full, directory.data(), directory.size());
	full[directory.size()] = '/';
	std::memcpy(full + directory.size() + 1, name.data(), name.size());
	full[directory.size() + 1 + name.size()] = '\0';
	return {full, directory.size() + 1 + name.size()};
}

[[nodiscard]] bool probe_command(std::string_view directory, std::string_view name) {
	char full[kPathBytes];
	if (joined(directory, name, full).empty())
		return false;
	struct ::stat info {};
	return ::stat(full, &info) == 0 && S_ISREG(info.st_mode) && ::access(full, X_OK) == 0;
}

} // namespace

bool directory_cache::path_has_command(std::string_view path, std::string_view name) {
	const std::size_t count = sync_path(path);
	for (std::size_t i = 0; i < count; ++i) {
		path_element& one = *_path[i];
		// COLD, WITH A WARM OWED (#356): a directory the warm has not read yet is
		// asked the uncached way, and is neither added to the watch nor read here.
		// Both are the warm's, and the warm is already on its way. An element
		// known absent since this epoch stays skipped.
		if (_warm_owed && !(one.state == element_state::watched && one.listing._loaded)) {
			if (one.state == element_state::absent && one.absent_epoch == _epoch)
				continue;
			if (probe_command(one.directory, name))
				return true;
			continue;
		}
		settle(one);
		if (one.state == element_state::uncached) {
			if (probe_command(one.directory, name))
				return true;
			continue;
		}
		const directory_listing* listing = path_listing(i);
		if (listing == nullptr)
			continue;
		const directory_listing::row* row = listing->find(name);
		if (row != nullptr && (listing->kind_of(*row) & entry_executable) != 0)
			return true;
	}
	return false;
}

std::optional<bool> directory_cache::path_has_command_at_once(std::string_view path,
                                                              std::string_view name,
                                                              const local_paths& local,
                                                              std::string_view directory) {
	const std::size_t count = sync_path(path);
	bool asked_all = true;
	for (std::size_t i = 0; i < count; ++i) {
		const path_element& one = *_path[i];
		if (one.state == element_state::absent && one.absent_epoch == _epoch)
			continue;
		const directory_listing::row* row = nullptr;
		if (one.state == element_state::watched && one.listing._loaded) {
			row = one.listing.find(name);
			if (row == nullptr)
				continue;
			if (row->epoch == _epoch) {
				if ((row->kind & entry_executable) != 0)
					return true;
				continue;
			}
		}
		// THE FILE AND NOT ITS DIRECTORY: a command on a local `$PATH` directory
		// may be a link into a mount.
		char full[kPathBytes];
		const std::string_view whole = joined(one.directory, name, full);
		if (whole.empty())
			continue;
		if (!local.reaches(whole, directory)) {
			asked_all = false;
			continue;
		}
		if (row != nullptr ? (one.listing.kind_of(*row) & entry_executable) != 0
		                   : probe_command(one.directory, name))
			return true;
	}
	return asked_all ? std::optional<bool>{false} : std::nullopt;
}

// --- The listing side ---------------------------------------------------------

void directory_cache::drop_listings() noexcept {
	_listings.clear();
	_listing_watch.close();
}

void directory_cache::drain_listings() noexcept {
	if (!_listing_watch.is_open())
		return;
	const unsigned fired = _listing_watch.drain();
	if (fired == 0)
		return;
	if ((fired & watch_identity) != 0) {
		drop_listings();
		return;
	}
	for (auto& one : _listings)
		one->listing.clear();
}

void directory_cache::check_working_directory() noexcept {
	struct ::stat here {};
	const bool known = ::stat(".", &here) == 0;
	if (known && _cwd_known && here.st_dev == _cwd_device && here.st_ino == _cwd_inode)
		return;
	// `cd`: every relative listing names a different directory now. Dropping the
	// side rather than the relative slots alone keeps the watch holding exactly
	// what the slots hold.
	const bool any_relative = std::any_of(_listings.begin(), _listings.end(),
	                                      [](const auto& one) { return one->relative; });
	if (any_relative)
		drop_listings();
	_cwd_known = known;
	_cwd_device = here.st_dev;
	_cwd_inode = here.st_ino;
}

bool directory_cache::listing_held(std::string_view directory) {
	drain_listings();
	if (!is_absolute(directory))
		check_working_directory();
	return std::any_of(_listings.begin(), _listings.end(), [directory](const auto& one) {
		return one->directory == directory && one->listing._loaded;
	});
}

const directory_listing* directory_cache::listing(std::string_view directory) {
	drain_listings();
	const bool relative = !is_absolute(directory);
	if (relative)
		check_working_directory();
	if (!_watch_allowed)
		return read_uncached(directory);

	for (auto& one : _listings) {
		if (one->directory != directory)
			continue;
		if (one->uncached)
			return read_uncached(directory);
		if (one->listing._loaded)
			return &one->listing;
		if (load(one->listing, directory))
			return &one->listing;
		one->uncached = true;
		return read_uncached(directory);
	}

	if (_listings.size() >= kMaxListings)
		drop_listings();
	if (!open_watch(_listing_watch))
		return read_uncached(directory);
	auto slot = tl::make_unique<listing_slot>();
	slot->directory.assign(directory);
	slot->relative = relative;
	slot->listing._epoch = &_epoch;
	if (!_listing_watch.add_directory(directory.empty() ? "." : slot->directory.c_str()))
		return read_uncached(directory);
	listing_slot& added = *slot;
	_listings.push_back(std::move(slot));
	if (load(added.listing, directory))
		return &added.listing;
	// Too big to keep, or gone between the watch and the read: remembered as an
	// uncached slot, so the next Tab reads it without adding it to the watch a
	// second time.
	added.uncached = true;
	return read_uncached(directory);
}

} // namespace lesh::ui
