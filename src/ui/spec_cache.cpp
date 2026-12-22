#include "ui/spec_cache.h"

#include "spec/spec_image.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::ui {

namespace {

void free_image(const void* image, std::size_t) noexcept { tl::free(const_cast<void*>(image)); }

// Every directory down to `dir`, made 0700 where missing.
bool make_directories(tl::small_string& dir) {
	struct stat st{};
	if (::stat(dir.c_str(), &st) == 0)
		return S_ISDIR(st.st_mode);
	const std::size_t slash = dir.rfind('/');
	if (slash != tl::small_string::npos && slash > 0) {
		tl::small_string parent{std::string_view{dir}.substr(0, slash)};
		if (!make_directories(parent))
			return false;
	}
	return ::mkdir(dir.c_str(), 0700) == 0 || errno == EEXIST;
}

bool write_all(int fd, const std::byte* data, std::size_t size) {
	std::size_t done = 0;
	while (done < size) {
		const ::ssize_t n = ::write(fd, data + done, size - done);
		if (n > 0)
			done += static_cast<std::size_t>(n);
		else if (n < 0 && errno == EINTR)
			continue;
		else
			return false;
	}
	return true;
}

} // namespace

bool stamp_file(const char* path, source_stamp& out) noexcept {
	struct stat st{};
	if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode))
		return false;
#if defined(__APPLE__)
	out.mtime_sec = st.st_mtimespec.tv_sec;
	out.mtime_nsec = st.st_mtimespec.tv_nsec;
#else
	out.mtime_sec = st.st_mtim.tv_sec;
	out.mtime_nsec = st.st_mtim.tv_nsec;
#endif
	out.size = static_cast<std::uint64_t>(st.st_size);
	out.inode = static_cast<std::uint64_t>(st.st_ino);
	out.device = static_cast<std::uint64_t>(st.st_dev);
	return true;
}

tl::small_string spec_cache::directory_for(std::string_view xdg_cache_home, std::string_view home) {
	tl::small_string out;
	if (!xdg_cache_home.empty() && xdg_cache_home[0] == '/')
		out.assign(xdg_cache_home);
	else if (!home.empty())
		out.assign(home).append("/.cache");
	else
		return out;
	out.append("/lesh/specs");
	return out;
}

tl::small_string spec_cache::entry_path(std::string_view kind, std::string_view name) const {
	tl::small_string out;
	if (_directory.empty() || name.empty())
		return out;
	static constexpr char hex[] = "0123456789ABCDEF";
	out.reserve(_directory.size() + name.size() + kind.size() + 2);
	out.assign(_directory).push_back('/');
	const std::size_t start = out.size();
	for (const char c : name) {
		const auto u = static_cast<unsigned char>(c);
		if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_'
		    || u == '-' || (u == '.' && out.size() != start)) {
			out.push_back(c);
		} else {
			out.push_back('%');
			out.push_back(hex[u >> 4]);
			out.push_back(hex[u & 0xF]);
		}
	}
	out.push_back('.');
	out.append(kind);
	// Room for mkstemp's ".XXXXXX" inside NAME_MAX; a longer name is uncached.
	if (out.size() - start + 7 > 255)
		out.clear();
	return out;
}

void spec_cache::key(std::string_view kind, std::uint32_t producer, std::string_view source,
                     const source_stamp& stamp) {
	_key.clear();
	const std::uint64_t words[] = {producer,
	                               static_cast<std::uint64_t>(stamp.mtime_sec),
	                               static_cast<std::uint64_t>(stamp.mtime_nsec),
	                               stamp.size,
	                               stamp.inode,
	                               stamp.device};
	_key.append(reinterpret_cast<const char*>(words), sizeof words);
	_key.append(kind);
	_key.push_back('\0');
	_key.append(source);
}

tl::unique<spec::command_spec> spec_cache::load(std::string_view kind, std::string_view name,
                                                std::uint32_t producer, std::string_view source,
                                                const source_stamp& stamp,
                                                std::span<std::byte> extra) {
	const tl::small_string path = entry_path(kind, name);
	if (path.empty())
		return nullptr;
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		++_stats.misses;
		return nullptr;
	}
	struct stat st{};
	if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0
	    || static_cast<std::uint64_t>(st.st_size) > 0xFFFFFFFFu) {
		::close(fd);
		++_stats.misses;
		return nullptr;
	}
	const auto size = static_cast<std::size_t>(st.st_size);
	// READ, NOT MAPPED. A mapping costs its faults and an munmap, measured
	// slower at every size the cache holds (#407 phase 4), and a file cut
	// short under a mapping is a SIGBUS where a short read is a miss.
	void* image = tl::alloc(size);
	std::size_t done = 0;
	while (image != nullptr && done < size) {
		const ::ssize_t n = ::read(fd, static_cast<char*>(image) + done, size - done);
		if (n > 0)
			done += static_cast<std::size_t>(n);
		else if (n < 0 && errno == EINTR)
			continue;
		else
			break;
	}
	::close(fd);
	if (image == nullptr || done != size) {
		tl::free(image);
		++_stats.misses;
		return nullptr;
	}
	const spec::command_spec::image_release release = free_image;
	key(kind, producer, source, stamp);
	std::span<const std::byte> stored;
	tl::unique<spec::command_spec> out = spec::read_image(image, size, _key, stored, release);
	if (out == nullptr || stored.size() != extra.size()) {
		if (out == nullptr)
			release(image, size);
		++_stats.misses;
		return nullptr;
	}
	if (!stored.empty())
		std::memcpy(extra.data(), stored.data(), stored.size());
	++_stats.hits;
	return out;
}

void spec_cache::store(std::string_view kind, std::string_view name, std::uint32_t producer,
                       std::string_view source, const source_stamp& stamp,
                       const spec::command_spec& spec, std::span<const std::byte> extra) {
	const tl::small_string path = entry_path(kind, name);
	if (path.empty())
		return;
	key(kind, producer, source, stamp);
	tl::vector<std::byte> image;
	spec::write_image(spec, _key, extra, image);
	tl::small_string temp{path};
	temp.append(".XXXXXX");
	int fd = ::mkstemp(temp.data());
	if (fd < 0 && errno == ENOENT) {
		tl::small_string directory{_directory};
		if (!make_directories(directory))
			return;
		temp.assign(path).append(".XXXXXX");
		fd = ::mkstemp(temp.data());
	}
	if (fd < 0)
		return;
	// mkstemp does not set it, and this is a shell: every command forks.
	(void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
	const bool written = write_all(fd, image.data(), image.size());
	const bool closed = ::close(fd) == 0;
	if (written && closed && ::rename(temp.c_str(), path.c_str()) == 0) {
		++_stats.writes;
		return;
	}
	(void)::unlink(temp.c_str());
}

} // namespace lesh::ui
