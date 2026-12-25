#include "ui/directory_cache.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/slow_paths.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#endif

namespace lesh::ui {

namespace {

// Longer than any PATH_MAX this runs on. An entry whose full name would not fit
// is DECLINED - no kind bits - rather than truncated into a different file's
// name (`editor_host.cpp`'s rule).
constexpr std::size_t kPathBytes = 4096;

// The epoch of what `learn_kinds` found for a listing that has none: such a
// listing is read again for every use, so it holds for this one.
constexpr std::uint32_t kThisRead = UINT32_MAX;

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

#ifdef __APPLE__
// `getattrlistbulk` answers `access` for each entry it lists. One `access` costs
// 150 thousand instructions here and one row of this 8 thousand, so a directory
// of 10000 files takes 8 ms where asking for each took 65. (In /usr/bin a row
// costs 20 thousand and an `access` 70, hence `expect`'s quarter.)
//
// Calls `each(name, d_type, may_run)`; `may_run` has no value where this is not
// `access`'s question: a mount that runs nothing, and a set-uid shell, whose
// `access` asks for the other user. False when the directory was not read whole.
template <typename Each>
[[nodiscard]] bool read_in_bulk(const char* path, Each&& each) {
	const int fd = ::open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return false;
	struct ::statfs mount {};
	const bool same_question = ::getuid() == ::geteuid() && ::fstatfs(fd, &mount) == 0
	                           && (mount.f_flags & MNT_NOEXEC) == 0;
	struct ::attrlist want {};
	want.bitmapcount = ATTR_BIT_MAP_COUNT;
	want.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | ATTR_CMN_USERACCESS;
	// The kernel packs them in this order, four bytes aligned.
	struct entry {
		std::uint32_t length;
		::attribute_set_t returned;
		::attrreference_t name;
		::fsobj_type_t type;
		std::uint32_t access;
	};
	tl::small_string buffer;
	buffer.resize(32u * 1024u);
	int count = 0;
	bool whole = true;
	while (whole && (count = ::getattrlistbulk(fd, &want, buffer.data(), buffer.size(), 0)) > 0) {
		const char* at = buffer.data();
		for (int i = 0; i < count; ++i) {
			std::uint32_t length = 0;
			std::memcpy(&length, at, sizeof(length));
			entry one {};
			std::memcpy(&one, at, std::min<std::size_t>(length, sizeof(one)));
			const char* const name = at + offsetof(entry, name) + one.name.attr_dataoffset;
			at += length;
			// An entry the filesystem would not describe: whoever wants every name
			// has to ask otherwise.
			if ((one.returned.commonattr & want.commonattr) != want.commonattr
			    || one.name.attr_length == 0) {
				whole = false;
				continue;
			}
			const std::uint8_t type = one.type == VREG    ? DT_REG
			                          : one.type == VDIR  ? DT_DIR
			                          : one.type == VLNK  ? DT_LNK
			                          : one.type == VBLK  ? DT_BLK
			                          : one.type == VCHR  ? DT_CHR
			                          : one.type == VSOCK ? DT_SOCK
			                          : one.type == VFIFO ? DT_FIFO
			                                              : DT_UNKNOWN;
			each(std::string_view{name, one.name.attr_length - 1}, type,
			     same_question ? std::optional<bool>{(one.access & X_OK) != 0} : std::nullopt);
		}
	}
	::close(fd);
	return whole && count == 0;
}
#endif

} // namespace

// ---------------------------------------------------------------------------
// One directory
// ---------------------------------------------------------------------------

bool directory_listing::read(std::string_view path, bool with_kinds) {
	clear();
	_path.assign(path);
	const auto add = [this](std::string_view name, std::uint8_t type) -> row* {
		// `.` and `..` are never candidates - see `posix_reader`.
		if (name == "." || name == ".." || name.size() > UINT16_MAX)
			return nullptr;
		row one;
		one.offset = static_cast<std::uint32_t>(_names.size());
		one.length = static_cast<std::uint16_t>(name.size());
		one.type = type;
		_names.append(name);
		_rows.push_back(one);
		return &_rows.back();
	};
	bool done = false;
#ifdef __APPLE__
	if (with_kinds) {
		done = read_in_bulk(_path.empty() ? "." : _path.c_str(),
		                    [&](std::string_view name, std::uint8_t type, std::optional<bool> may_run) {
			                    row* const one = add(name, type);
			                    if (one == nullptr || type != DT_REG || !may_run.has_value())
				                    return;
			                    one->kind = *may_run ? entry_executable : std::uint8_t{0};
			                    one->epoch = epoch();
		                    });
		if (done) {
			_learned = epoch();
		} else {
			clear();
		}
	}
#else
	(void)with_kinds;
#endif
	if (!done) {
		// `opendir` needs a NUL; `_path` is that copy, and it keeps its capacity.
		DIR* dir = ::opendir(_path.empty() ? "." : _path.c_str());
		if (dir == nullptr)
			return false;
		while (const dirent* found = ::readdir(dir)) {
#ifdef DT_UNKNOWN
			(void)add(found->d_name, found->d_type);
#else
			(void)add(found->d_name, 0);
#endif
		}
		::closedir(dir);
	}
	if (!_path.empty() && _path.back() != '/')
		_path.push_back('/');
	sort();
	return true;
}

void directory_listing::told(std::string_view names, std::string_view kinds) {
	clear();
	_told = true;
	_names.reserve(names.size());
	for (std::size_t at = 0; !names.empty(); ++at) {
		const std::size_t end = names.find('\0');
		std::string_view name = names.substr(0, end);
		names.remove_prefix(end == std::string_view::npos ? names.size() : end + 1);
		name.remove_prefix(name.rfind('/') + 1);
		const char said = at < kinds.size() ? kinds[at] : '?';
		// A pattern that matched nothing stands for itself, and is no file.
		if (name.empty() || name == "." || name == ".." || name.size() > UINT16_MAX || said == '-'
		    || (said == '?' && (name == "*" || name == ".*")))
			continue;
		row one;
		one.offset = static_cast<std::uint32_t>(_names.size());
		one.length = static_cast<std::uint16_t>(name.size());
		one.kind = said == '?'                  ? entry_unsaid
		           : said == 'd' || said == 'D' ? entry_directory
		           : said == 'x' || said == 'X' ? entry_executable
		                                        : 0;
		if (said >= 'A' && said <= 'Z')
			one.kind |= entry_symlink;
		_names.append(name);
		_rows.push_back(one);
	}
	sort();
}

void directory_listing::sort() {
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
	_learned = 0;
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

bool directory_listing::is_file(const row& one) noexcept {
#ifdef DT_UNKNOWN
	return one.type == DT_REG;
#else
	(void)one;
	return false;
#endif
}

std::uint32_t directory_listing::epoch() const noexcept {
	return _epoch != nullptr ? *_epoch : kThisRead;
}

bool directory_listing::wants_count() const noexcept {
#ifdef __APPLE__
	return !_told && _rows.size() >= 16 && _learned != epoch();
#else
	return false;
#endif
}

void directory_listing::expect(std::size_t files) const noexcept {
#ifdef __APPLE__
	if (files >= _rows.size() / 4 && wants_count())
		learn_kinds();
#else
	(void)files;
#endif
}

std::uint8_t directory_listing::kind_of(const row& one) const noexcept {
	if (_told || one.epoch == epoch())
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
		bool regular = false;
#ifdef DT_UNKNOWN
		// A LINK MAY LEAD INTO A MOUNT, from any directory. While nobody knows
		// where to, that is not kept: a child may say a moment later.
		if (one.type != DT_REG && _slow != nullptr && *_slow != nullptr) {
			bool here = true;
			const std::optional<std::uint8_t> said =
				(*_slow)->kind({full, _path.size() + one.length}, here, regular);
			if (!here) {
				if (!said.has_value())
					return kind;
				one.kind = kind | *said;
				if (_epoch != nullptr)
					one.epoch = *_epoch;
				return one.kind;
			}
		}
#endif
		struct ::stat info {};
		if (regular) {
			if (::access(full, X_OK) == 0)
				kind |= entry_executable;
		} else if (::stat(full, &info) == 0) {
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

#ifdef __APPLE__
// Only what `d_type` called a regular file, by the name it was listed under. The
// rest - a link, a file made since - `kind_of` asks for itself.
void directory_listing::learn_kinds() const noexcept {
	_learned = epoch();
	(void)read_in_bulk(_path.empty() ? "." : _path.c_str(),
	                   [this](std::string_view name, std::uint8_t type, std::optional<bool> may_run) {
		                   if (type != DT_REG || !may_run.has_value())
			                   return;
		                   const row* const found = find(name);
		                   if (found == nullptr || found->type != DT_REG)
			                   return;
		                   found->kind = *may_run ? entry_executable : std::uint8_t{0};
		                   found->epoch = _learned;
	                   });
}
#endif

// ---------------------------------------------------------------------------
// The cache
// ---------------------------------------------------------------------------

directory_cache::directory_cache() noexcept { _scratch._slow = &_slow; }

directory_cache::~directory_cache() = default;

bool directory_cache::local(std::string_view directory) const {
	return _slow == nullptr || _slow->local(directory);
}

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

bool directory_cache::load(directory_listing& listing, std::string_view directory, bool with_kinds) {
	++_reads;
	if (!listing.read(directory, with_kinds))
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

const directory_listing* directory_cache::read_uncached(std::string_view directory, bool with_kinds) {
	if (_scratch._rows.capacity() > kMaxRows)
		_scratch.release();
	++_reads;
	if (!_scratch.read(directory, with_kinds))
		return nullptr;
	return &_scratch;
}

const directory_listing* directory_cache::read_slow(std::string_view directory, bool named) {
	bool here = false;
	const directory_listing* const said = _slow->entries(directory, named, here);
	return here ? read_uncached(directory) : said;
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
			one->listing._slow = &_slow;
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

bool directory_cache::keep(path_element& one) {
	settle(one);
	if (one.state == element_state::watched && !one.listing._loaded
	    && !load(one.listing, one.directory))
		// Unreadable or too big to keep: it stays in the watch, harmlessly, and
		// is read every time from here on.
		one.state = element_state::uncached;
	return one.state == element_state::watched;
}

const directory_listing* directory_cache::path_listing(std::size_t index) {
	if (index >= _path.size())
		return nullptr;
	path_element& one = *_path[index];
	if (!one.listing._loaded && !local(one.directory))
		return read_slow(one.directory, false);
	if (keep(one))
		return &one.listing;
	return one.state == element_state::uncached ? read_uncached(one.directory) : nullptr;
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
		if (!one.listing._loaded && !local(one.directory))
			continue;
		const std::size_t reads = _reads;
		(void)keep(one);
		if (_reads != reads && _warm_next < count)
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

} // namespace

bool directory_cache::path_has_command(std::string_view path, std::string_view name) {
	return find_command(path, name, true).value_or(false);
}

std::optional<bool> directory_cache::ask_command(const path_element& one,
                                                 const directory_listing::row* row,
                                                 std::string_view name, bool asks) {
	// THE FILE AND NOT ITS DIRECTORY: a command on a local `$PATH` directory may
	// be a link into a mount.
	char full[kPathBytes];
	const std::string_view whole = joined(one.directory, name, full);
	if (whole.empty())
		return false;
	if (_slow != nullptr && (row == nullptr || !_slow->local(whole)))
		return _slow->is_command(full, asks);
	return row != nullptr ? (one.listing.kind_of(*row) & entry_executable) != 0 : runs(full);
}

std::optional<bool> directory_cache::find_command(std::string_view path, std::string_view name,
                                                  bool reads) {
	const std::size_t count = sync_path(path);
	bool passed_over = false;
	for (std::size_t i = 0; i < count; ++i) {
		path_element& one = *_path[i];
		if (one.state == element_state::absent && one.absent_epoch == _epoch)
			continue;
		const bool loaded = one.state == element_state::watched && one.listing._loaded;
		// COLD, WITH A WARM OWED (#356): a directory the warm has not read yet is
		// asked about the one name, and is neither added to the watch nor read
		// here. Both are the warm's, and the warm is already on its way.
		if (!loaded && reads && !_warm_owed && local(one.directory))
			(void)keep(one);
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
		} else if (one.state == element_state::absent && one.absent_epoch == _epoch) {
			continue;
		}
		const std::optional<bool> said = ask_command(one, row, name, false);
		if (said == true)
			return true;
		passed_over = passed_over || !said.has_value();
	}
	if (!passed_over)
		return false;
	// ONLY NOW THE ONES THAT MAY NOT ANSWER: most names are found before.
	bool asked_all = true;
	for (std::size_t i = 0; i < count; ++i) {
		const path_element& one = *_path[i];
		const bool loaded = one.state == element_state::watched && one.listing._loaded;
		const directory_listing::row* const row = loaded ? one.listing.find(name) : nullptr;
		if ((loaded && (row == nullptr || row->epoch == _epoch))
		    || (one.state == element_state::absent && one.absent_epoch == _epoch))
			continue;
		const std::optional<bool> said = ask_command(one, row, name, true);
		if (said == true)
			return true;
		asked_all = asked_all && said.has_value();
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
	// In a directory that may not answer nothing relative is kept.
	const bool known = local(".") && ::stat(".", &here) == 0;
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

const directory_listing* directory_cache::listing(std::string_view directory, bool with_kinds) {
	drain_listings();
	if (!local(directory))
		return read_slow(directory, true);
	const bool relative = !is_absolute(directory);
	if (relative)
		check_working_directory();
	if (!_watch_allowed)
		return read_uncached(directory, with_kinds);

	for (auto& one : _listings) {
		if (one->directory != directory)
			continue;
		if (one->uncached)
			return read_uncached(directory, with_kinds);
		if (one->listing._loaded)
			return &one->listing;
		if (load(one->listing, directory, with_kinds))
			return &one->listing;
		one->uncached = true;
		return read_uncached(directory, with_kinds);
	}

	if (_listings.size() >= kMaxListings)
		drop_listings();
	if (!open_watch(_listing_watch))
		return read_uncached(directory, with_kinds);
	auto slot = tl::make_unique<listing_slot>();
	slot->directory.assign(directory);
	slot->relative = relative;
	slot->listing._epoch = &_epoch;
	slot->listing._slow = &_slow;
	if (!_listing_watch.add_directory(directory.empty() ? "." : slot->directory.c_str()))
		return read_uncached(directory, with_kinds);
	listing_slot& added = *slot;
	_listings.push_back(std::move(slot));
	if (load(added.listing, directory, with_kinds))
		return &added.listing;
	// Too big to keep, or gone between the watch and the read: remembered as an
	// uncached slot, so the next Tab reads it without adding it to the watch a
	// second time.
	added.uncached = true;
	return read_uncached(directory, with_kinds);
}

} // namespace lesh::ui
