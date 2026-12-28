#pragma once

// FILES SOMEBODY ELSE WROTE, FOR THE COMPLETER (#407): a repository's refs, a
// `package.json`, a Makefile. They come with whatever was cloned or unpacked, so
// two things hold for all of them.
//
// READING ENDS. Only a regular file is read, up to a given size: a fifo named
// `Makefile` opens and never answers, and a file may have any length.
//
// NOTHING IN THEM IS FOR THE TERMINAL. A name with a control character, or with a
// byte that is no UTF-8, is not offered at all (`presentable`): git, npm and make
// have no use for one, and on the line it would not look like what it is. A
// description has them taken out (`append_clean`).

#include "leshtl/nul_terminated.h"
#include "leshtl/small_string.h"
#include "substrate/grapheme.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui {

// A file or a directory as it was when it was read. All zero for none.
struct file_stamp {
	std::int64_t seconds = 0;
	std::int64_t nanoseconds = 0;
	std::int64_t size = 0;
	std::uint64_t inode = 0;
	std::uint64_t device = 0;

	friend bool operator==(const file_stamp&, const file_stamp&) noexcept = default;
	[[nodiscard]] bool exists() const noexcept { return inode != 0; }

	[[nodiscard]] static file_stamp from(const struct ::stat& info) noexcept {
		file_stamp out;
#ifdef __APPLE__
		out.seconds = static_cast<std::int64_t>(info.st_mtimespec.tv_sec);
		out.nanoseconds = static_cast<std::int64_t>(info.st_mtimespec.tv_nsec);
#else
		out.seconds = static_cast<std::int64_t>(info.st_mtim.tv_sec);
		out.nanoseconds = static_cast<std::int64_t>(info.st_mtim.tv_nsec);
#endif
		out.size = static_cast<std::int64_t>(info.st_size);
		out.inode = static_cast<std::uint64_t>(info.st_ino);
		out.device = static_cast<std::uint64_t>(info.st_dev);
		return out;
	}
	[[nodiscard]] static file_stamp of(std::string_view path) {
		struct ::stat info {};
		return ::stat(tl::nul_terminated{path}.c_str(), &info) == 0 ? from(info) : file_stamp{};
	}
};

// A descriptor on the regular file at `path`, or -1.
[[nodiscard]] inline int open_regular(std::string_view path, file_stamp& stamp) {
	const int fd = ::open(tl::nul_terminated{path}.c_str(),
	                      O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
	struct ::stat info {};
	if (fd >= 0 && (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))) {
		::close(fd);
		return -1;
	}
	stamp = file_stamp::from(info);
	return fd;
}

// Appends up to `most` bytes; 0 at the end, or for an error.
inline std::size_t read_some(int fd, tl::small_string& into, std::size_t most) {
	const std::size_t had = into.size();
	into.resize(had + most);
	::ssize_t got = 0;
	do
		got = ::read(fd, into.data() + had, most);
	while (got < 0 && errno == EINTR);
	into.resize(had + (got > 0 ? static_cast<std::size_t>(got) : 0));
	return got > 0 ? static_cast<std::size_t>(got) : 0;
}

enum class from_end : bool { no, yes };

// The regular file at `path` into `into`, replacing it. A longer one than `most`
// is not read, or with `from_end` only its end, from the first whole line. False
// when there is nothing to use.
[[nodiscard]] inline bool read_regular(std::string_view path, tl::small_string& into,
                                       std::size_t most, file_stamp& stamp,
                                       from_end tail = from_end::no) {
	into.clear();
	stamp = {};
	const int fd = open_regular(path, stamp);
	if (fd < 0)
		return false;
	std::size_t left = static_cast<std::size_t>(stamp.size);
	const bool cut = left > most;
	if (cut && (tail == from_end::no || ::lseek(fd, static_cast<::off_t>(left - most), SEEK_SET) < 0)) {
		::close(fd);
		return false;
	}
	left = cut ? most : left;
	into.reserve(left);
	while (left != 0) {
		const std::size_t got = read_some(fd, into, left);
		if (got == 0)
			break;
		left -= got;
	}
	::close(fd);
	if (cut)
		into.erase(0, std::string_view{into}.find('\n') + 1);  // npos + 1 is 0: no line at all
	return true;
}

// No line of git's own files is as long; a file with one that is, is something else.
inline constexpr std::size_t kLongestLine = 8192;

[[nodiscard]] inline std::string_view without_line_end(std::string_view text) noexcept {
	while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
		text.remove_suffix(1);
	return text;
}

// `path` as it is meant in `directory`.
inline void place_in(std::string_view directory, std::string_view path, tl::small_string& into) {
	if (path.starts_with('/')) {
		into.assign(path);
		return;
	}
	into.assign(directory);
	into.push_back('/');
	into.append(path);
}

// Whether every character of `name` may be shown: UTF-8 with no control or format
// character, which is what turns text around or starts an escape sequence.
[[nodiscard]] inline bool presentable(std::string_view name) noexcept {
	for (std::size_t at = 0; at < name.size();) {
		const auto byte = static_cast<unsigned char>(name[at]);
		if (byte >= 0x20 && byte < 0x7f) {
			++at;
			continue;
		}
		const grapheme::decoded one = grapheme::decode(name, at);
		if (!one.valid || grapheme::lookup(one.cp).cluster_break == grapheme::gcb::control
		    || byte < 0x20)
			return false;
		at += one.length;
	}
	return true;
}

// A name that can stand on a line as an operand: shown as it is, and no option.
[[nodiscard]] inline bool usable_name(std::string_view name) noexcept {
	return !name.empty() && name.front() != '-' && presentable(name);
}

// `text` for a description: a blank where a control character was.
inline void append_clean(std::string_view text, tl::small_string& into) {
	std::size_t clean = 0;
	for (std::size_t at = 0; at < text.size();) {
		const auto byte = static_cast<unsigned char>(text[at]);
		std::size_t length = 1;
		if (byte < 0x20 || byte >= 0x7f) {
			const grapheme::decoded one = grapheme::decode(text, at);
			length = one.length;
			if (byte < 0x20 || !one.valid
			    || grapheme::lookup(one.cp).cluster_break == grapheme::gcb::control) {
				into.append(text.substr(clean, at - clean));
				into.push_back(' ');
				clean = at + length;
			}
		}
		at += length;
	}
	into.append(text.substr(clean));
}

} // namespace lesh::ui
