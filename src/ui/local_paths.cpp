#include "ui/local_paths.h"

#include <algorithm>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include "substrate/read_file.h"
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

void local_paths::refuse(std::string_view mount) {
	if (mount.size() > 1)
		_refused.emplace_back(as_seen(mount));
}

void local_paths::refresh() {
	_refused.clear();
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
		for (int skipped = 0; skipped < 4; ++skipped)
			field.remove_prefix(std::min(field.size(), field.find(' ') + 1));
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
		refuse(point);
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
		if ((one.f_flags & MNT_LOCAL) == 0
		    || (point.starts_with("/Volumes/") && disk_of(one.f_mntfromname) != system))
			refuse(point);
	}
#endif
}

bool local_paths::refused(std::string_view path) const noexcept {
	const std::string_view seen = as_seen(path);
	for (const tl::small_string& mount : _refused)
		if (same_path(seen, mount))
			return true;
	return false;
}

bool local_paths::reaches(std::string_view path, std::string_view directory) const noexcept {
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
	if (path.empty() || !put_in_front(path))
		return false;
	if (path.front() != '/'
	    && (directory.empty() || directory.front() != '/' || !put_in_front(directory)))
		return false;

	char walked[kPathBytes];
	std::size_t length = 0;
	int links = 0;
	while (at < sizeof(pending)) {
		const std::string_view rest{pending + at, sizeof(pending) - at};
		const std::string_view one = rest.substr(0, rest.find('/'));
		at += one.size() + 1;
		if (one.empty() || one == ".")
			continue;
		if (one == "..") {
			while (length > 0 && walked[--length] != '/') {
			}
			continue;
		}
		const std::size_t parent = length;
		if (length + one.size() + 2 > sizeof(walked))
			return false;
		walked[length++] = '/';
		std::memcpy(walked + length, one.data(), one.size());
		length += one.size();
		walked[length] = '\0';
		// BEFORE it is looked up: the lookup is what waits.
		if (refused(std::string_view{walked, length}))
			return false;
		// Where the walk ends, `stat` ends too, with the same error.
		struct ::stat info {};
		if (::lstat(walked, &info) != 0)
			return true;
		if (!S_ISLNK(info.st_mode))
			continue;
		if (++links > kMaxLinks)
			return true;
		char target[kPathBytes];
		const ::ssize_t got = ::readlink(walked, target, sizeof(target));
		if (got <= 0)
			return true;
		if (!put_in_front(std::string_view{target, static_cast<std::size_t>(got)}))
			return false;
		length = target[0] == '/' ? 0 : parent;
	}
	return true;
}

} // namespace lesh::ui
