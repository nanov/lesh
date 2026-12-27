#include "runtime/script_host.h"

#include "runtime/builtins.h"
#include "runtime/signals.h"
#include "runtime/zsh_options.h"
#include "substrate/collate.h"
#include "substrate/numeric.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(__APPLE__)
#include <climits>
#include <cstdlib>
#include <stdio_ext.h>
#endif

namespace lesh::runtime {

void drop_nul_bytes(tl::string& script) {
	const size_t first = script.view().find('\0');
	if (first == std::string_view::npos) [[likely]]
		return;
	size_t kept = first;
	for (size_t i = first; i < script.size(); ++i)
		if (script[i] != '\0')
			script.data()[kept++] = script[i];
	script.resize(kept);
}

namespace {

// The longest shebang line read. The kernels differ - macOS reads 512 bytes
// and refuses a longer line with ENOEXEC, Linux reads 256 and (depending on
// the version) truncates - so a line that does not end inside the shorter of
// the two is not classified at all, and goes to execve.
constexpr size_t kShebangBytes = 256;

bool blank(char c) noexcept { return c == ' ' || c == '\t'; }

bool same_image(const struct stat& st, const image_identity& self) noexcept {
	return self.known && S_ISREG(st.st_mode) && st.st_dev == self.dev && st.st_ino == self.ino;
}

// The executable path the new image would report: the path exec was given, on
// both kernels (shell_state's resolve_own_path) - on Linux made absolute
// against the directory it starts in, which is this one.
void own_path_for(const char* exec_path, tl::string& into) {
#if defined(__APPLE__)
	into.assign(std::string_view{exec_path});
#else
	into.clear();
	if (exec_path[0] != '/') {
		char cwd[PATH_MAX];
		if (::getcwd(cwd, sizeof cwd) != nullptr) {
			into.assign(std::string_view{cwd});
			into.push_back('/');
		}
	}
	into.append(std::string_view{exec_path});
#endif
}

// The words of a shebang line after the interpreter, the kernel's way: macOS
// splits on blanks with no quoting, Linux passes the rest - trimmed - as one
// argument. Offsets into `line`.
struct word {
	size_t at;
	size_t size;
};

size_t split_arguments(std::string_view rest, size_t base, word (&words)[kShebangBytes]) {
	size_t n = 0;
#if defined(__APPLE__)
	size_t i = 0;
	while (i < rest.size()) {
		while (i < rest.size() && blank(rest[i]))
			++i;
		const size_t start = i;
		while (i < rest.size() && !blank(rest[i]))
			++i;
		if (i > start)
			words[n++] = {base + start, i - start};
	}
#else
	size_t start = 0, end = rest.size();
	while (start < end && blank(rest[start]))
		++start;
	while (end > start && blank(rest[end - 1]))
		--end;
	if (end > start)
		words[n++] = {base + start, end - start};
#endif
	return n;
}

// PATH from an environment block, as env(1) would read it.
bool path_of(char* const* envp, std::string_view& into) noexcept {
	for (char* const* e = envp; e != nullptr && *e != nullptr; ++e)
		if (std::strncmp(*e, "PATH=", 5) == 0) {
			into = std::string_view{*e + 5};
			return true;
		}
	return false;
}

// What execvp in `env` would run for `name`: the first candidate on PATH that
// is a regular, executable file. False when that is not decidable here - no
// PATH, a candidate execvp would stop at with an error - or there is none.
bool env_target(std::string_view name, char* const* envp, tl::string& found) {
	if (name.find('/') != std::string_view::npos) {
		found.assign(name);
		return true;
	}
	std::string_view path;
	if (!path_of(envp, path))
		return false;
	size_t at = 0;
	while (at <= path.size()) {
		const size_t colon = path.find(':', at);
		std::string_view dir =
			path.substr(at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
		if (dir.empty())
			dir = ".";
		found.assign(dir);
		found.push_back('/');
		found.append(name);
		struct stat st{};
		if (::stat(found.c_str(), &st) == 0) {
			if (S_ISREG(st.st_mode) && ::access(found.c_str(), X_OK) == 0)
				return true;
		} else if (errno != ENOENT && errno != ENOTDIR && errno != EACCES) {
			return false;
		}
		if (colon == std::string_view::npos)
			break;
		at = colon + 1;
	}
	return false;
}

void purge(std::FILE* stream) noexcept {
#if defined(__APPLE__) || defined(__FreeBSD__)
	(void)::fpurge(stream);
#else
	::__fpurge(stream);
#endif
}

void append_word(fresh_invocation& out, tl::vector<size_t>& offsets, std::string_view w) {
	offsets.push_back(out.bytes.size());
	out.bytes.append(w);
	out.bytes.push_back('\0');
}

} // namespace

image_identity identity_of(std::string_view path) noexcept {
	image_identity id;
	if (path.empty())
		return id;
	char buffer[1024];
	if (path.size() >= sizeof buffer)
		return id;
	std::memcpy(buffer, path.data(), path.size());
	buffer[path.size()] = '\0';
	struct stat st{};
	if (::stat(buffer, &st) != 0 || !S_ISREG(st.st_mode))
		return id;
	id.dev = st.st_dev;
	id.ino = st.st_ino;
	id.known = true;
	return id;
}

script_kind lesh_shebang(const char* file, char* const* args, char* const* envp,
                         const image_identity& self, fresh_invocation& out) {
	if (!self.known)
		return script_kind::other;
	const int fd = ::open(file, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		// The answers execve would give for the same pathname, so the search
		// may take them instead of asking twice.
		if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP || errno == ENAMETOOLONG)
			return script_kind::missing;
		return script_kind::other;
	}
	// Three calls for a binary - open, one read, close - and the rest only for
	// a file that starts `#!`. One read of 256 bytes costs what one of 2 does.
	char line[kShebangBytes];
	ssize_t got;
	do
		got = ::read(fd, line, sizeof line);
	while (got < 0 && errno == EINTR);
	if (got < 3 || line[0] != '#' || line[1] != '!') {
		::close(fd);
		return script_kind::other;
	}
	struct stat script{};
	const bool regular = ::fstat(fd, &script) == 0 && S_ISREG(script.st_mode);
	::close(fd);
	// The script itself must be one execve would accept: executable.
	if (!regular || ::access(file, X_OK) != 0)
		return script_kind::other;
	const auto* newline = static_cast<const char*>(std::memchr(line, '\n', static_cast<size_t>(got)));
	if (newline == nullptr)
		return script_kind::other;
	const std::string_view text{line + 2, static_cast<size_t>(newline - line - 2)};
	// Only the bytes both kernels read the same way: no NUL, no CR, no control
	// character but the tab.
	for (const char c : text)
		if ((static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7f)
			return script_kind::other;

	size_t i = 0;
	while (i < text.size() && blank(text[i]))
		++i;
	const size_t interp_at = i;
	while (i < text.size() && !blank(text[i]))
		++i;
	if (i == interp_at)
		return script_kind::other;
	const tl::string interpreter{text.substr(interp_at, i - interp_at)};
	word words[kShebangBytes];
	const size_t count = split_arguments(text.substr(i), 2 + i, words);
	const auto word_at = [&](size_t k) {
		return std::string_view{line + words[k].at, words[k].size};
	};

	// What starts lesh, and with which argv[0] and arguments before the file.
	tl::vector<size_t> offsets;
	struct stat st{};
	size_t first_argument = 0;
	if (::stat(interpreter.c_str(), &st) == 0 && same_image(st, self) &&
	    ::access(interpreter.c_str(), X_OK) == 0) {
		append_word(out, offsets, interpreter);
		own_path_for(interpreter.c_str(), out.own_path);
	} else if (std::string_view{interpreter} == "/usr/bin/env"
#if !defined(__APPLE__)
	           || std::string_view{interpreter} == "/bin/env"
#endif
	) {
		// `env NAME [args]`, and nothing env would read as its own: no option,
		// no assignment.
		if (count == 0)
			return script_kind::other;
		const std::string_view name = word_at(0);
		if (name.starts_with('-') || name.find('=') != std::string_view::npos)
			return script_kind::other;
		tl::string target;
		if (!env_target(name, envp, target) || ::stat(target.c_str(), &st) != 0 ||
		    !same_image(st, self) || ::access(target.c_str(), X_OK) != 0)
			return script_kind::other;
		// execvp hands the program the name it was asked for as argv[0].
		append_word(out, offsets, name);
		own_path_for(target.c_str(), out.own_path);
		first_argument = 1;
	} else {
		return script_kind::other;
	}
	for (size_t k = first_argument; k < count; ++k)
		append_word(out, offsets, word_at(k));
	append_word(out, offsets, std::string_view{file});

	for (const size_t at : offsets)
		out.argv.push_back(out.bytes.data() + at);
	for (size_t k = 1; args[k] != nullptr; ++k)
		out.argv.push_back(args[k]);
	out.argv.push_back(nullptr);
	return script_kind::lesh;
}

bool no_shebang(std::string_view self, const image_identity& identity, const char* file,
                char* const* args, fresh_invocation& out) {
	if (self.empty())
		return false;
	out.bytes.assign(self);
	struct stat st{};
	// The re-exec would load whatever is at `self` NOW; only this image may
	// stand in for it.
	if (::stat(out.bytes.c_str(), &st) != 0 || !same_image(st, identity))
		return false;
	out.bytes.push_back('\0');
	const size_t file_at = out.bytes.size();
	out.bytes.append(std::string_view{file});
	out.bytes.push_back('\0');
	out.own_path.assign(self);
	// argv as run_as_script builds it: <self> <file> <the original arguments>.
	out.argv.push_back(out.bytes.data());
	out.argv.push_back(out.bytes.data() + file_at);
	for (size_t k = 1; args[k] != nullptr; ++k)
		out.argv.push_back(args[k]);
	out.argv.push_back(nullptr);
	return true;
}

void reset_process_for_fresh_image() noexcept {
	// Caught signals to SIG_DFL; SIG_IGN and SIG_DFL stay as they are, which is
	// exactly what execve does. The mask is the caller's - execve keeps it too.
	for (int signo = 1; signo < NSIG; ++signo) {
		struct sigaction current{};
		if (::sigaction(signo, nullptr, &current) != 0)
			continue;
		if (current.sa_handler == SIG_DFL || current.sa_handler == SIG_IGN)
			continue;
		struct sigaction dfl{};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		(void)::sigaction(signo, &dfl, nullptr);
	}
	forget_pending_signals();
	forget_scheduled();
	forget_ptys();
	collate::forget_categories();
	zsh_opt::patterns_off = 0;

	// stdio: whatever the parent left in a buffer was flushed before the fork,
	// so a purge loses nothing an exec would have kept, and an input buffer (a
	// Lua `io.read`) is dropped as an exec drops it.
	purge(stdin);
	purge(stdout);
	purge(stderr);
	::clearerr(stdin);
	::clearerr(stdout);
	::clearerr(stderr);

	// Every descriptor marked close-on-exec, closed. Listed first and closed
	// after, so the listing's own descriptor is not among them; the parent's
	// spares sit at 10 and above, so this is a short list.
	int marked[256];
	for (;;) {
		size_t count = 0;
		bool more = false;
		DIR* dir = ::opendir("/dev/fd");
		if (dir == nullptr) {
			// No listing: the slow walk, bounded by the descriptor limit.
			const long limit = ::sysconf(_SC_OPEN_MAX);
			const int top = limit > 0 && limit < 65536 ? static_cast<int>(limit) : 65536;
			for (int fd = 0; fd < top; ++fd) {
				const int flags = ::fcntl(fd, F_GETFD);
				if (flags != -1 && (flags & FD_CLOEXEC) != 0)
					(void)::close(fd);
			}
			break;
		}
		const int own = ::dirfd(dir);
		while (const dirent* entry = ::readdir(dir)) {
			const numeric_result name =
				parse_integer(entry->d_name, numeric_site::descriptor_listing);
			if (name.status != numeric_parse::ok)
				continue;
			const int fd = static_cast<int>(name.value);
			if (fd == own)
				continue;
			const int flags = ::fcntl(fd, F_GETFD);
			if (flags == -1 || (flags & FD_CLOEXEC) == 0)
				continue;
			if (count == sizeof marked / sizeof marked[0]) {
				more = true;
				break;
			}
			marked[count++] = fd;
		}
		::closedir(dir);
		for (size_t k = 0; k < count; ++k)
			(void)::close(marked[k]);
		if (!more)
			break;
	}
}

} // namespace lesh::runtime
