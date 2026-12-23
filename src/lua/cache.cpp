#include "lua/cache.h"
#include "lua/protected.h"
#include "leshtl/decimal.h"
#include "leshtl/small_string.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
}
// The one private LuaJIT header lesh reads, for one compile-time fact: whether
// this build's bytecode is GC64. It is a property of the vendored tree we
// compiled, so reading it here cannot drift from the library we link.
#include "lj_arch.h"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::lua::cache {

namespace {

// NOT stripped (#258, decision 2): the line info stays, so a runtime error
// raised from a cached chunk still says `init.lua:N:`. Stripping would save
// a few kilobytes per entry and nothing measurable at load; ADR-0012.
constexpr bool kStrip = false;

struct stamp {
	uint64_t size = 0;
	int64_t sec = 0;
	int64_t nsec = 0;
	bool operator==(const stamp&) const = default;
};

stamp stamp_of(const struct stat& st) {
	stamp s;
	s.size = static_cast<uint64_t>(st.st_size);
#if defined(__APPLE__)
	s.sec = st.st_mtimespec.tv_sec;
	s.nsec = st.st_mtimespec.tv_nsec;
#else
	s.sec = st.st_mtim.tv_sec;
	s.nsec = st.st_mtim.tv_nsec;
#endif
	return s;
}

bool stat_file(const tl::small_string& path, stamp& out) {
	struct stat st{};
	if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
		return false;
	out = stamp_of(st);
	return true;
}

// The whole file, and the stamp of the descriptor it was read through - so the
// header written for a parse describes the bytes that were parsed, even if the
// file changes while this runs.
bool read_file(const tl::small_string& path, tl::small_string& out, stamp* st_out) {
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	struct stat st{};
	if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		::close(fd);
		return false;
	}
	if (st_out != nullptr)
		*st_out = stamp_of(st);
	out.clear();
	out.reserve(static_cast<size_t>(st.st_size));
	char chunk[16384];
	for (;;) {
		const ssize_t n = ::read(fd, chunk, sizeof(chunk));
		if (n > 0) {
			out.append(chunk, static_cast<size_t>(n));
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		::close(fd);
		return n == 0;
	}
}

tl::small_string header_for(const stamp& s, std::string_view source) {
	tl::small_string h = "lesh-luac 1\n";
	h += build_id();
	h += '\n';
	h += tl::decimal{s.size};
	h += ' ';
	h += tl::decimal{s.sec};
	h += ' ';
	h += tl::decimal{s.nsec};
	h += '\n';
	h += source;
	h += '\n';
	return h;
}

// Splits an entry into its source path and bytecode, checking the two lines
// that do not depend on the source. False is a miss.
bool parse_entry(std::string_view entry, stamp& st, std::string_view& source,
                 std::string_view& bytecode) {
	std::string_view lines[4];
	size_t at = 0;
	for (auto& line : lines) {
		const size_t nl = entry.find('\n', at);
		if (nl == std::string_view::npos)
			return false;
		line = entry.substr(at, nl - at);
		at = nl + 1;
	}
	if (lines[0] != "lesh-luac 1" || lines[1] != build_id())
		return false;
	const tl::small_string numbers{lines[2]};
	unsigned long long size = 0;
	long long sec = 0;
	long long nsec = 0;
	if (std::sscanf(numbers.c_str(), "%llu %lld %lld", &size, &sec, &nsec) != 3)
		return false;
	st.size = size;
	st.sec = sec;
	st.nsec = nsec;
	source = lines[3];
	bytecode = entry.substr(at);
	return true;
}

bool make_directories(const tl::small_string& dir) {
	struct stat st{};
	if (::stat(dir.c_str(), &st) == 0)
		return S_ISDIR(st.st_mode);
	const size_t slash = dir.rfind('/');
	if (slash != tl::small_string::npos && slash > 0 && !make_directories(dir.substr(0, slash)))
		return false;
	return ::mkdir(dir.c_str(), 0700) == 0 || errno == EEXIST;
}

int dump_writer(lua_State*, const void* p, size_t size, void* ud) {
	static_cast<tl::small_string*>(ud)->append(static_cast<const char*>(p), size);
	return 0;
}

// The chunk on top of the stack, as stripped bytecode. `string.dump` is the one
// door to stripping (`lua_dump` never strips); the runtime stashed it in the
// registry before any user code could replace the global.
bool dump_top(lua_State* L, tl::small_string& out) {
	if (!kStrip)
		return lua_dump(L, dump_writer, &out) == 0;
	lua_getfield(L, LUA_REGISTRYINDEX, "lesh.string_dump");
	if (!lua_isfunction(L, -1)) {
		lua_pop(L, 1);
		return false;
	}
	lua_pushvalue(L, -2);
	lua_pushliteral(L, "s");
	if (protected_call(L, 2, 1) != 0) {
		lua_pop(L, 1);
		return false;
	}
	size_t n = 0;
	const char* s = lua_tolstring(L, -1, &n);
	if (s != nullptr)
		out.assign(s, n);
	lua_pop(L, 1);
	return s != nullptr;
}

// Every failure is silent: the entry is rebuilt on the next load.
void write_entry(const tl::small_string& entry, const tl::small_string& header, const tl::small_string& bytecode) {
	if (replace_file(entry, header, bytecode))
		++stats().writes;
}

// Tries an entry already read into memory. True with the chunk pushed on a
// hit; false with the stack unchanged on any miss.
bool try_hit(lua_State* L, std::string_view bytecode, const stamp& recorded,
             const tl::small_string& source, std::string_view chunkname) {
	stamp now;
	if (!stat_file(source, now) || !(now == recorded))
		return false;
	const tl::small_string name = "@" + tl::small_string{chunkname};
	if (luaL_loadbufferx(L, bytecode.data(), bytecode.size(), name.c_str(), "b") != 0) {
		lua_pop(L, 1);
		return false;
	}
	++stats().hits;
	return true;
}

// Reads and splits an entry. False is a miss.
bool read_entry(const tl::small_string& entry, tl::small_string& bytes, stamp& recorded,
                std::string_view& source, std::string_view& bytecode) {
	return !entry.empty() && read_file(entry, bytes, nullptr)
	    && parse_entry(bytes, recorded, source, bytecode);
}

// The miss: parse `source`, push the chunk, and write the entry.
int parse_and_store(lua_State* L, const tl::small_string& source, std::string_view chunkname,
                    const tl::small_string& entry) {
	tl::small_string text;
	stamp st;
	if (!read_file(source, text, &st)) {
		lua_pushfstring(L, "%s: cannot read", tl::small_string{chunkname}.c_str());
		return LUA_ERRFILE;
	}
	const tl::small_string name = "@" + tl::small_string{chunkname};
	++stats().parses;
	const int status = luaL_loadbufferx(L, text.data(), text.size(), name.c_str(), "t");
	if (status != 0 || entry.empty() || source.find('\n') != tl::small_string::npos)
		return status;
	tl::small_string bytecode;
	if (dump_top(L, bytecode))
		write_entry(entry, header_for(st, source), bytecode);
	return 0;
}

} // namespace

bool read_file(const tl::small_string& path, tl::small_string& out) {
	return read_file(path, out, nullptr);
}

// temp + rename, in the file's own directory so the rename never crosses a
// filesystem.
bool replace_file(const tl::small_string& path, std::string_view head, std::string_view body) {
	const size_t slash = path.rfind('/');
	if (slash == tl::small_string::npos || !make_directories(path.substr(0, slash)))
		return false;
	tl::small_string temp = path + ".XXXXXX";
	const int fd = ::mkstemp(temp.data());
	if (fd < 0)
		return false;
	bool ok = true;
	for (const std::string_view part : {head, body}) {
		size_t done = 0;
		while (ok && done < part.size()) {
			const ssize_t n = ::write(fd, part.data() + done, part.size() - done);
			if (n > 0)
				done += static_cast<size_t>(n);
			else if (n < 0 && errno == EINTR)
				continue;
			else
				ok = false;
		}
	}
	int error = ok ? 0 : errno;
	if (::close(fd) != 0 && ok) {
		ok = false;
		error = errno;
	}
	if (ok && ::rename(temp.c_str(), path.c_str()) == 0)
		return true;
	if (ok)
		error = errno;
	(void)::unlink(temp.c_str());
	errno = error;
	return false;
}

counters& stats() noexcept {
	static counters c;
	return c;
}

std::string_view build_id() noexcept {
	static const tl::small_string id = tl::small_string{LUAJIT_VERSION} + (LJ_GC64 ? " gc64" : " gc32")
		+ (kStrip ? " stripped" : " debug");
	return id;
}

tl::small_string entry_path(std::string_view cache_dir, std::string_view key) {
	if (cache_dir.empty())
		return {};
	static constexpr char hex[] = "0123456789ABCDEF";
	tl::small_string name;
	name.reserve(key.size() + 16);
	for (const char c : key) {
		const auto u = static_cast<unsigned char>(c);
		if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.'
		    || u == '_' || u == '-') {
			name.push_back(c);
		} else {
			name.push_back('%');
			name.push_back(hex[u >> 4]);
			name.push_back(hex[u & 0xF]);
		}
	}
	// Room for mkstemp's ".XXXXXX" inside NAME_MAX. A longer key is uncached
	// rather than truncated, because a truncated key could name another file's
	// entry - the header's source line would catch it, but only after a read.
	if (name.size() + 7 > 255)
		return {};
	return tl::small_string{cache_dir} + "/" + name;
}

int load_file(lua_State* L, const tl::small_string& path, std::string_view cache_dir,
              std::string_view chunkname) {
	const tl::small_string entry = entry_path(cache_dir, path);
	tl::small_string bytes;
	stamp recorded;
	std::string_view source;
	std::string_view bytecode;
	if (read_entry(entry, bytes, recorded, source, bytecode) && source == path
	    && try_hit(L, bytecode, recorded, path, chunkname))
		return 0;
	return parse_and_store(L, path, chunkname, entry);
}

int load_module(lua_State* L, std::string_view module_root, std::string_view name,
                std::string_view cache_dir, tl::small_string& resolved) {
	if (module_root.empty() || name.empty())
		return -1;
	tl::small_string relative{name};
	for (char& c : relative)
		if (c == '.')
			c = '/';
	const tl::small_string root{module_root};
	const tl::small_string first = root + "/" + relative + ".lua";
	const tl::small_string second = root + "/" + relative + "/init.lua";
	const tl::small_string entry = entry_path(cache_dir, "require:" + root + ":" + tl::small_string{name});

	// The hit: the header says where `name` went last time, so no search.
	{
		tl::small_string bytes;
		stamp recorded;
		std::string_view source;
		std::string_view bytecode;
		if (read_entry(entry, bytes, recorded, source, bytecode)
		    && (source == first || source == second)) {
			// Precedence: `name.lua` appearing beside a cached `name/init.lua`
			// takes over, as a fresh search would decide.
			stamp shadow;
			const bool shadowed = source == second && stat_file(first, shadow);
			const tl::small_string path{source};
			if (!shadowed
			    && try_hit(L, bytecode, recorded, path, tl::small_string{"lua/"} + path.substr(root.size() + 1))) {
				resolved = path;
				return 0;
			}
		}
	}

	// The search, two patterns and no more.
	stamp st;
	if (stat_file(first, st))
		resolved = first;
	else if (stat_file(second, st))
		resolved = second;
	else
		return -1;
	return parse_and_store(L, resolved, tl::small_string{"lua/"} + resolved.substr(root.size() + 1), entry);
}

} // namespace lesh::lua::cache
