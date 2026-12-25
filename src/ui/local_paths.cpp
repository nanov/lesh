#include "ui/local_paths.h"
#include "leshtl/hash.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include "substrate/numeric.h"
#include "substrate/read_file.h"
#include <sys/sysmacros.h>
#else
#include <sys/mount.h>
#include <sys/param.h>
#endif

namespace lesh::ui {

namespace {

// `directory_cache.cpp`'s bound: a path longer than this is refused.
constexpr std::size_t kPathBytes = 4096;
// Past it `stat` answers ELOOP.
constexpr int kMaxLinks = 40;

#if defined(__APPLE__)
// The data volume shows its directories twice, here and at the root.
constexpr std::string_view kDataVolume = "/System/Volumes/Data/";
#endif

[[nodiscard]] std::string_view as_seen(std::string_view path) noexcept {
#if defined(__APPLE__)
	if (path.starts_with(kDataVolume))
		path.remove_prefix(kDataVolume.size() - 1);
#endif
	return path;
}

// Case ignored: on a disk that ignores it, `/volumes/nas` is the mount too, and
// on one that does not the price is a word left plain.
[[nodiscard]] bool same_path(std::string_view a, std::string_view b) noexcept {
	if (a.size() != b.size())
		return false;
	for (std::size_t i = 0; i < a.size(); ++i) {
		const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
		if (lower(a[i]) != lower(b[i]))
			return false;
	}
	return true;
}

#if defined(__linux__)

// By name, as /proc/self/mountinfo has it; `file_watch.cpp` has the same ones by
// number.
[[nodiscard]] bool may_wait(std::string_view type) noexcept {
	for (const std::string_view one : {"nfs", "cifs", "smb", "fuse", "afs", "ceph", "coda", "9p",
	                                   "lustre", "gfs2", "ocfs2", "autofs"})
		if (type.starts_with(one))
			return true;
	return false;
}

// `98:0 ...`
[[nodiscard]] dev_t device_of(std::string_view field) noexcept {
	const digit_run major = scan_digits(field, 10, UINT32_MAX);
	field.remove_prefix(std::min(field.size(), major.consumed + 1));
	const digit_run minor = scan_digits(field, 10, UINT32_MAX);
	return makedev(static_cast<unsigned>(major.value), static_cast<unsigned>(minor.value));
}

#else

// `/dev/disk3s1s1` is `disk3`.
[[nodiscard]] std::string_view disk_of(std::string_view device) noexcept {
	constexpr std::string_view prefix = "/dev/disk";
	if (!device.starts_with(prefix))
		return {};
	std::size_t end = prefix.size();
	while (end < device.size() && device[end] >= '0' && device[end] <= '9')
		++end;
	return device.substr(0, end);
}

#endif

} // namespace

namespace {

void add(tl::vector<local_paths::mount>& into, std::string_view point, bool network, dev_t device) {
	if (point.size() > 1)
		into.push_back(local_paths::mount{tl::small_string{as_seen(point)}, network, device});
}

void read_mounts(tl::vector<local_paths::mount>& into) {
	into.clear();
#if defined(__linux__)
	tl::small_string table;
	if (!read_file("/proc/self/mountinfo", table))
		return;
	// `36 35 98:0 /root /mount/point options [tags] - type source options`, a
	// blank in the point as `\040`.
	for (std::string_view rest{table}; !rest.empty();) {
		const std::string_view line = rest.substr(0, rest.find('\n'));
		rest.remove_prefix(std::min(rest.size(), line.size() + 1));
		const std::size_t dash = line.find(" - ");
		if (dash == std::string_view::npos || !may_wait(line.substr(dash + 3)))
			continue;
		std::string_view field = line;
		dev_t device = 0;
		for (int skipped = 0; skipped < 4; ++skipped) {
			if (skipped == 2)
				device = device_of(field);
			field.remove_prefix(std::min(field.size(), field.find(' ') + 1));
		}
		field = field.substr(0, field.find(' '));
		tl::small_string point;
		for (std::size_t i = 0; i < field.size(); ++i) {
			if (field[i] == '\\' && i + 3 < field.size()) {
				point.push_back(static_cast<char>((field[i + 1] - '0') * 64 + (field[i + 2] - '0') * 8
				                                  + (field[i + 3] - '0')));
				i += 3;
			} else {
				point.push_back(field[i]);
			}
		}
		add(into, point, true, device);
	}
#else
	// MNT_NOWAIT: what the kernel holds, no server asked. A few more than the
	// count, for a mount that arrives in between.
	const int count = ::getfsstat(nullptr, 0, MNT_NOWAIT);
	if (count <= 0)
		return;
	tl::vector<struct statfs> mounts;
	mounts.resize(static_cast<std::size_t>(count) + 4);
	const int got = ::getfsstat(mounts.data(),
	                            static_cast<int>(mounts.size() * sizeof(struct statfs)), MNT_NOWAIT);
	std::string_view system;
	for (int i = 0; i < got; ++i)
		if (std::string_view{mounts[static_cast<std::size_t>(i)].f_mntonname} == "/")
			system = disk_of(mounts[static_cast<std::size_t>(i)].f_mntfromname);
	for (int i = 0; i < got; ++i) {
		const struct statfs& one = mounts[static_cast<std::size_t>(i)];
		const std::string_view point{one.f_mntonname};
		const bool network = (one.f_flags & MNT_LOCAL) == 0;
		if (network || (point.starts_with("/Volumes/") && disk_of(one.f_mntfromname) != system))
			add(into, point, network, one.f_fsid.val[0]);
	}
#endif
}

// THE LAST TABLE READ, for whoever looks next: the prompt's git module and the
// editor look within a millisecond of each other. One thread (ADR-0011).
struct mount_table {
	tl::vector<local_paths::mount> mounts;
	local_paths::clock::time_point at{};
	bool read = false;
	std::uint32_t number = 0;
};

[[nodiscard]] mount_table& last_table() noexcept {
	static mount_table one;
	return one;
}

} // namespace

void local_paths::refuse(std::string_view point, bool network) {
	_refused.resize(_kept);
	add(_refused, point, network, 0);
	_kept = _refused.size();
	_read = false;
}

void local_paths::note_network(std::string_view directory) {
	add(_noted, directory, true, 0);
}

void local_paths::command_boundary() noexcept {
	_read = false;
	last_table().read = false;
}

void local_paths::refresh() {
	mount_table& last = last_table();
	// A test's clock says nothing about when the kernel was asked.
	if (!last.read || _now != &clock::now || clock::now() - last.at >= k_fresh) {
		read_mounts(last.mounts);
		last.read = true;
		last.at = clock::now();
		++last.number;
	}
	take_last();
}

void local_paths::take_last() {
	const mount_table& last = last_table();
	_taken = last.number;
	_refused.resize(_kept);
	for (const mount& one : last.mounts)
		_refused.push_back(one);
	std::fill(std::begin(_walked), std::end(_walked), 0);
}

void local_paths::settle() {
	if (const clock::time_point now = _now(); !_read || now - _at >= k_fresh) {
		refresh();
		_read = true;
		_at = now;
	}
}

const local_paths::mount* local_paths::spelled_on(std::string_view path) {
	if (last_table().number == 0)
		settle();
	else if (_taken != last_table().number)
		take_last();
	path = as_seen(path);
	for (const tl::vector<mount>* const list : {&_refused, &_noted})
		for (const mount& one : *list)
			if (path.size() >= one.point.size() && same_path(path.substr(0, one.point.size()), one.point)
			    && (path.size() == one.point.size() || path[one.point.size()] == '/'))
				return &one;
	return nullptr;
}

const local_paths::mount* local_paths::with_device(dev_t device) {
	settle();
	for (const mount& one : _refused)
		if (device != 0 && one.device == device)
			return &one;
	return nullptr;
}

const local_paths::mount* local_paths::refused(std::string_view path) const noexcept {
	const std::string_view seen = as_seen(path);
	for (const mount& one : _refused)
		if (same_path(seen, one.point))
			return &one;
	return nullptr;
}

bool local_paths::walked_through(std::string_view directory) const noexcept {
	const std::uint64_t hash = tl::hash_bytes(directory) | 1;
	return _walked[(hash >> 32) % k_walked] == hash;
}

void local_paths::remember(std::string_view directory) noexcept {
	const std::uint64_t hash = tl::hash_bytes(directory) | 1;
	_walked[(hash >> 32) % k_walked] = hash;
}

local_paths::found local_paths::look(std::string_view path, std::string_view directory) {
	settle();
	// What is still to walk, filled from the back: a link's target goes in front
	// of the rest. Every piece ends in a slash.
	char pending[kPathBytes];
	std::size_t at = sizeof(pending);
	const auto put_in_front = [&pending, &at](std::string_view text) {
		if (text.size() + 1 > at)
			return false;
		pending[--at] = '/';
		at -= text.size();
		std::memcpy(pending + at, text.data(), text.size());
		return true;
	};
	if (path.empty())
		return {answer::nothing};
	if (!put_in_front(path))
		return {};
	if (path.front() != '/'
	    && (directory.empty() || directory.front() != '/' || !put_in_front(directory)))
		return {};

	char walked[kPathBytes];
	std::size_t length = 0;
	// A name in a directory walked before, spelled the same: only the name is left.
	if (const std::size_t slash = path.rfind('/');
	    path.front() == '/' && slash > 0 && slash + 2 < sizeof(walked) && walked_through(path.substr(0, slash))) {
		std::memcpy(walked, path.data(), slash);
		length = slash;
		at += slash + 1;
	}
	int links = 0;
	answer last = answer::other;
	while (at < sizeof(pending)) {
		const std::string_view rest{pending + at, sizeof(pending) - at};
		const std::string_view one = rest.substr(0, rest.find('/'));
		at += one.size() + 1;
		if (one.empty() || one == ".")
			continue;
		if (one == "..") {
			while (length > 0 && walked[--length] != '/') {
			}
			last = answer::other;
			continue;
		}
		const std::size_t parent = length;
		if (length + one.size() + 2 > sizeof(walked))
			return {};
		walked[length++] = '/';
		std::memcpy(walked + length, one.data(), one.size());
		length += one.size();
		const std::string_view here{walked, length};
		last = answer::other;
		if (walked_through(here))
			continue;
		// BEFORE it is looked up: the lookup is what waits.
		if (const mount* const on = refused(here); on != nullptr)
			return {answer::refused, on};
		walked[length] = '\0';
		// Where the walk ends, `stat` ends too, with the same error.
		struct ::stat info {};
		if (::lstat(walked, &info) != 0)
			return {answer::nothing};
		if (S_ISDIR(info.st_mode))
			remember(here);
		else if (S_ISREG(info.st_mode))
			last = answer::file;
		if (!S_ISLNK(info.st_mode))
			continue;
		if (++links > kMaxLinks)
			return {answer::nothing};
		char target[kPathBytes];
		const ::ssize_t got = ::readlink(walked, target, sizeof(target));
		if (got <= 0)
			return {answer::other};
		if (!put_in_front(std::string_view{target, static_cast<std::size_t>(got)}))
			return {};
		length = target[0] == '/' ? 0 : parent;
	}
	return {last};
}

} // namespace lesh::ui
