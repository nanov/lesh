#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/byte_stream.h"
#include "leshnici/coreutils/grep/regex.h"
#include "leshtl/nul_terminated.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "runtime/cooperation.h"
#include "substrate/numeric.h"
#include "substrate/unicode_ctype.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <regex.h>
#include <span>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#if defined(__APPLE__)
#include <xlocale.h>
#endif

// `grep` (#436). It answers as the grep that PATH leads to does - macOS's BSD
// grep or GNU grep 3.12, byte for byte in output, messages and status - and what
// it cannot answer that way it does not run: `grep_declines` says so before the
// command is classified, and the shell runs that very binary as the external
// command it is. So nothing here reports a usage error or a bad pattern.
//
// WHAT IS LEFT TO THE REAL ONE: every option not in `read_options`, two options
// that do not combine alike in both, a pattern `regex::compile` refuses, a
// locale whose characters are not Unicode's, and a grep that is neither of the
// two. tools/grep_diff.py is where "byte for byte" is checked.
//
// THE LOOP BELOW IS GNU GREP'S IN SHAPE (grep.c's `grep`, `grepbuf` and
// `prtext`, written again, not copied): blocks of whole lines, with the lines
// that may still be wanted as context kept at the front of the buffer. The
// block sizes are the real ones', because they show: where standard input is
// left, and how far into a file a NUL byte is looked for.

namespace lesh::leshnici::coreutils {

namespace {

using grep::flavour;
using grep::line;
using grep::syntax_kind;

enum class listing : std::uint8_t { none, matching, not_matching };
enum class colour : std::uint8_t { never, always, automatic };
enum class names : std::uint8_t { by_count, always, never };

struct settings {
	flavour real = flavour::none;
	syntax_kind syntax = syntax_kind::basic;
	bool syntax_given = false;
	bool invert = false, ignore_case = false, word = false, whole_line = false;
	bool count = false, quiet = false, only = false, number = false, silent = false;
	bool text = false, line_buffered = false, context = false;
	listing list = listing::none;
	colour paint = colour::never;
	names prefix = names::by_count;
	bool utf8 = false;
	long before = 0, after = 0;
	long max = -1;
	bool have_patterns = false;
	bool pattern_file = false;
	bool no_patterns = false;  // pattern files with nothing in them
	tl::string patterns;       // one a line, each with its '\n'
	tl::vector<const char*> operands;
};

// --- the options ------------------------------------------------------------

[[nodiscard]] bool read_number(std::string_view text, long& out) noexcept {
	const digit_run run = scan_digits(text, 10, 999'999'999);
	out = static_cast<long>(run.value);
	return run.consumed != 0 && run.consumed == text.size() && !run.overflowed;
}

void add_patterns(settings& s, std::string_view text) {
	s.have_patterns = true;
	s.patterns.append(text);
	s.patterns.push_back('\n');
}

// A regular file's, or /dev/null's; anything else can be read only once.
[[nodiscard]] bool add_pattern_file(settings& s, const char* name) {
	const int fd = ::open(name, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return false;
	struct stat st {};
	bool ok = ::fstat(fd, &st) == 0 && st.st_size <= 64 * 1024 &&
	          (S_ISREG(st.st_mode) || std::string_view{name} == "/dev/null");
	const std::size_t before = s.patterns.size();
	char block[4096];
	while (ok) {
		const ssize_t got = ::read(fd, block, sizeof block);
		if (got < 0 && errno == EINTR)
			continue;
		ok = got >= 0 && s.patterns.size() <= 128 * 1024;
		if (got <= 0)
			break;
		s.patterns.append({block, static_cast<std::size_t>(got)});
	}
	::close(fd);
	if (s.patterns.size() != before && s.patterns.back() != '\n')
		s.patterns.push_back('\n');
	s.have_patterns = s.pattern_file = true;
	return ok;
}

// False for anything the real one is to answer.
[[nodiscard]] bool read_options(settings& s, char** argv) {
	const auto syntax = [&](syntax_kind which) {
		if (s.syntax_given && s.syntax != which)
			return false;
		s.syntax_given = true;
		s.syntax = which;
		return true;
	};
	const auto simple = [&](char letter) {
		switch (letter) {
			case 'E': return syntax(syntax_kind::extended);
			case 'F': return syntax(syntax_kind::fixed);
			case 'G': return syntax(syntax_kind::basic);
			case 'i': s.ignore_case = true; return true;
			case 'v': s.invert = true; return true;
			case 'c': s.count = true; return true;
			case 'n': s.number = true; return true;
			case 'q': s.quiet = true; return true;
			case 'l':
				if (s.list == listing::not_matching)
					return false;
				s.list = listing::matching;
				return true;
			case 'L':
				if (s.list == listing::matching)
					return false;
				s.list = listing::not_matching;
				return true;
			case 'o': s.only = true; return true;
			case 'w': s.word = true; return true;
			case 'x': s.whole_line = true; return true;
			case 'h':
				if (s.prefix == names::always)
					return false;
				s.prefix = names::never;
				return true;
			case 'H':
				if (s.prefix == names::never)
					return false;
				s.prefix = names::always;
				return true;
			case 's': s.silent = true; return true;
			case 'a': s.text = true; return true;
			default: return false;
		}
	};
	const auto valued = [&](char letter, const char* value) {
		switch (letter) {
			case 'e': add_patterns(s, value); return true;
			case 'f': return add_pattern_file(s, value);
			case 'A': s.context = true; return read_number(value, s.after);
			case 'B': s.context = true; return read_number(value, s.before);
			case 'C':
				s.context = true;
				if (!read_number(value, s.after))
					return false;
				s.before = s.after;
				return true;
			case 'm': return read_number(value, s.max) && s.max != 0;
			default: return false;
		}
	};
	struct long_name {
		std::string_view name;
		char letter;
	};
	static constexpr long_name kSimple[] = {
		{"extended-regexp", 'E'}, {"fixed-strings", 'F'}, {"basic-regexp", 'G'},
		{"ignore-case", 'i'}, {"invert-match", 'v'}, {"count", 'c'}, {"line-number", 'n'},
		{"quiet", 'q'}, {"silent", 'q'}, {"files-with-matches", 'l'},
		{"files-without-match", 'L'}, {"only-matching", 'o'}, {"word-regexp", 'w'},
		{"line-regexp", 'x'}, {"no-filename", 'h'}, {"with-filename", 'H'},
		{"no-messages", 's'}, {"text", 'a'},
	};
	static constexpr long_name kValued[] = {
		{"regexp=", 'e'}, {"file=", 'f'}, {"after-context=", 'A'}, {"before-context=", 'B'},
		{"context=", 'C'}, {"max-count=", 'm'},
	};
	const auto spelled = [&](std::string_view word) {
		for (const long_name& one : kSimple)
			if (word == one.name)
				return simple(one.letter);
		for (const long_name& one : kValued)
			if (word.starts_with(one.name))
				return valued(one.letter, word.data() + one.name.size());
		if (word == "line-buffered") {
			s.line_buffered = true;
			return true;
		}
		if (!word.starts_with("color") && !word.starts_with("colour"))
			return false;
		word.remove_prefix(word.starts_with("color") ? 5 : 6);
		if (word.empty() || word == "=auto")
			s.paint = colour::automatic;
		else if (word == "=always")
			s.paint = colour::always;
		else if (word == "=never")
			s.paint = colour::never;
		else
			return false;
		return true;
	};

	bool options = true;
	const char* pattern = nullptr;
	for (++argv; *argv != nullptr; ++argv) {
		const char* word = *argv;
		if (!options || word[0] != '-' || word[1] == '\0') {
			s.operands.push_back(word);
			continue;
		}
		if (word[1] == '-') {
			if (word[2] == '\0')
				options = false;
			else if (!spelled(word + 2))
				return false;
			continue;
		}
		while (*++word != '\0') {
			if (std::strchr("efABCm", *word) == nullptr) {
				if (!simple(*word))
					return false;
				continue;
			}
			const char letter = *word;
			const char* const value = word[1] != '\0' ? word + 1 : *++argv;
			if (value == nullptr || !valued(letter, value))
				return false;
			break;
		}
	}
	if (!s.have_patterns) {
		if (s.operands.empty())
			return false;
		pattern = s.operands[0];
		s.operands.erase(s.operands.begin());
		add_patterns(s, pattern);
	}
	s.no_patterns = s.patterns.empty();

	// What the two do not do alike, or one of them oddly.
	if (s.only && (s.invert || s.context))
		return false;
	if ((s.count || s.max >= 0) && s.list != listing::none)
		return false;
	return true;
}

// --- which grep, and in which locale ----------------------------------------

// Between commands, for the shell's life. Null until the first grep.
struct memory {
	tl::string path;      // PATH, and what it led to
	tl::string found;
	tl::string looked_at;  // the binary `real` is about
	flavour real = flavour::none;
	bool searched = false;

	tl::string locale;    // the eight variables, one a line, and the answer
	bool locale_known = false, locale_ok = false, utf8 = false;

	grep::regex compiled;
	grep::regex_options with;
	tl::string patterns;
	bool ready = false, usable = false;

	tl::vector<char> buffer;
#if defined(__APPLE__)
	// BSD grep's own matcher, for the lines it does not read as text. See
	// bsd_match.
	tl::vector<regex_t> system;
	bool system_ready = false, system_reads_bytes = false, system_finds = false;
	locale_t unicode = nullptr;
#endif

	void drop_system() noexcept {
#if defined(__APPLE__)
		for (regex_t& one : system)
			::regfree(&one);
		system.clear();
		system_ready = false;
#endif
	}
};
memory* g_memory = nullptr;

[[nodiscard]] memory& remembered() {
	if (g_memory == nullptr)
		g_memory = new (tl::alloc(sizeof(memory))) memory;
	return *g_memory;
}

// What the binary says it is. Only the versions the harness has compared.
[[nodiscard]] flavour flavour_of([[maybe_unused]] const char* path) noexcept {
	flavour out = flavour::none;
#if defined(__APPLE__)
	const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return out;
	struct stat st {};
	if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 4096 &&
	    st.st_size < 16 * 1024 * 1024) {
		const auto size = static_cast<std::size_t>(st.st_size);
		void* const at = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
		if (at != MAP_FAILED) {
			const char* const bytes = static_cast<const char*>(at);
			const auto holds = [&](std::string_view text) {
				grep::needle one;
				for (const char c : text)
					one.push(c, false);
				one.choose();
				return one.find(bytes, bytes + size) != nullptr;
			};
			std::uint32_t magic = 0;
			std::memcpy(&magic, bytes, sizeof magic);
			const bool program = magic == 0xFEEDFACFU || magic == 0xBEBAFECAU;
			if (program && holds(" (BSD grep, GNU compatible) ") && holds("2.6.0-FreeBSD"))
				out = flavour::bsd;
			else if (program && holds("GNU grep") && holds(std::string_view{"\0003.12\0", 6}))
				out = flavour::gnu;
			(void)::munmap(at, size);
		}
	}
	::close(fd);
#endif
	return out;
}

// The grep the shell would run: what `hash` holds, or the first in PATH.
[[nodiscard]] flavour real_grep(const runtime::shell_state& state) {
	std::string_view path;
	if (!state.lookup("PATH", path))
		return flavour::none;
	memory& m = remembered();
	const char* const hashed = state.commands().find("grep", path);
	if (hashed == nullptr && (!m.searched || m.path.view() != path)) {
		m.searched = true;
		m.path = path;
		m.found.clear();
		for (std::size_t at = 0; at <= path.size();) {
			const std::size_t colon = std::min(path.find(':', at), path.size());
			const std::string_view directory = path.substr(at, colon - at);
			// A relative entry leads somewhere else after a `cd`.
			if (directory.empty() || directory[0] != '/') {
				m.searched = false;
				return flavour::none;
			}
			tl::string candidate{directory};
			candidate += "/grep";
			struct stat st {};
			if (::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
			    ::access(candidate.c_str(), X_OK) == 0) {
				m.found = candidate.view();
				break;
			}
			at = colon + 1;
		}
	}
	const std::string_view found = hashed != nullptr ? std::string_view{hashed} : m.found.view();
	if (found.empty() || found[0] != '/')
		return flavour::none;
	if (m.looked_at.view() != found) {
		m.looked_at = found;
		m.real = flavour_of(m.looked_at.c_str());
	}
	return m.real;
}

// The environment the command would be given: its own `NAME=value` words, as
// they stand in the line, over the shell's exported variables.
struct environment {
	const runtime::shell_state& state;
	std::span<const std::string_view> assignments;
	bool deciding;  // before the call; in it, the words are applied already
	bool ok = true;

	[[nodiscard]] std::string_view operator()(std::string_view name) {
		for (std::size_t i = assignments.size(); i-- > 0;) {
			const std::string_view one = assignments[i];
			if (!one.starts_with(name) || one.size() == name.size())
				continue;
			const char after = one[name.size()];
			if (after == '+' || after == '[')
				ok = false;
			if (after != '=')
				continue;
			const std::string_view value = one.substr(name.size() + 1);
			// Its text is its value only where nothing in it expands.
			for (const char c : value)
				if (static_cast<unsigned char>(c) >= 0x80 ||
				    (!((c | 0x20) >= 'a' && (c | 0x20) <= 'z') && !(c >= '0' && c <= '9') &&
				     std::strchr("-_.@", c) == nullptr))
					ok = false;
			return value;
		}
		std::string_view value;
		if (!state.lookup(name, value))
			return {};
		// Set and not exported: the real grep does not see it, and in the call
		// it could not be told from a word of the command's own.
		if (deciding && !value.empty() && !state.is_exported(name))
			ok = false;
		return value;
	}
};

[[nodiscard]] bool is_c_locale(std::string_view name) noexcept {
	return name.empty() || name == "C" || name == "POSIX";
}

// Whether characters are UTF-8 there; false when it is a locale we do not know.
[[nodiscard]] bool read_locale(environment& env, flavour real, bool& utf8) {
	static constexpr std::string_view kNames[] = {
		"LC_ALL", "LANG", "LC_CTYPE", "LC_COLLATE", "LC_MESSAGES",
		"LC_MONETARY", "LC_NUMERIC", "LC_TIME",
	};
	tl::string key;
	for (const std::string_view name : kNames) {
		key.append(env(name));
		key.push_back('\n');
	}
	// GNU grep looks its messages up in this one's languages first.
	const bool languages = !env("LANGUAGE").empty();
	memory& m = remembered();
	if (!m.locale_known || m.locale.view() != key.view()) {
		std::string_view values[std::size(kNames)];
		std::string_view rest = key;
		for (std::string_view& value : values) {
			const std::size_t end = rest.find('\n');
			value = rest.substr(0, end);
			rest.remove_prefix(end + 1);
		}
		m.locale_known = m.locale_ok = true;
		m.utf8 = false;
		const auto place = [](std::string_view name, std::string_view category, struct stat& st) {
			if (name.find('/') != std::string_view::npos)
				return false;
			tl::string path{"/usr/share/locale/"};
			path += name;
			path += '/';
			path += category;
			return ::stat(path.c_str(), &st) == 0;
		};
		// One category whose locale does not exist, and setlocale refuses all.
		for (std::size_t i = 2; i < std::size(kNames); ++i) {
			const std::string_view name =
				!values[0].empty() ? values[0] : !values[i].empty() ? values[i] : values[1];
			if (is_c_locale(name))
				continue;
			struct stat st {}, unicode {};
			if (!place(name, kNames[i], st)) {
				m.locale_ok = false;
			} else if (kNames[i] == "LC_CTYPE") {
				// Every UTF-8 locale of macOS is this one file.
				if (place("C.UTF-8", "LC_CTYPE", unicode) && st.st_ino == unicode.st_ino &&
				    st.st_dev == unicode.st_dev)
					m.utf8 = true;
				else
					m.locale_ok = false;
			} else if (kNames[i] == "LC_MESSAGES" && !name.starts_with("en_") &&
			           !name.starts_with("C.") && name != "UTF-8") {
				m.locale_ok = false;
			}
		}
		m.locale = std::move(key);
	}
	utf8 = m.utf8;
	return m.locale_ok && !(languages && real == flavour::gnu);
}

// --- the pattern ------------------------------------------------------------

[[nodiscard]] bool split_patterns(const settings& s, tl::vector<std::string_view>& out) {
	std::string_view rest = s.patterns;
	bool empty = false;
	while (!rest.empty()) {
		const std::size_t end = rest.find('\n');
		out.push_back(rest.substr(0, end));
		empty = empty || end == 0;
		if (out.back().find('\0') != std::string_view::npos)
			return false;
		rest.remove_prefix(end + 1);
	}
	if (s.real == flavour::bsd) {
		// BSD grep tries its patterns one by one, which shows when a word is
		// asked for; and keeps an empty one apart from the rest.
		if (s.word && out.size() > 1)
			return false;
		if (empty && (s.word || (s.whole_line && out.size() > 1)))
			return false;
	}
	return true;
}

// The pattern list compiled, or the one from last time when it is the same: a
// loop, and the call that follows the question.
[[nodiscard]] bool prepare(const settings& s) {
	if (s.no_patterns)
		return true;
	memory& m = remembered();
	const grep::regex_options with{
		.real = s.real,
		.syntax = s.syntax,
		.utf8 = s.utf8,
		.ignore_case = s.ignore_case,
		.whole_line = s.whole_line,
		.whole_word = s.word && s.real == flavour::gnu,
	};
	if (m.ready && m.with == with && m.patterns.view() == s.patterns.view())
		return m.usable;
	tl::vector<std::string_view> each;
	m.drop_system();
	m.with = with;
	m.patterns = s.patterns.view();
	m.ready = true;
	m.usable = split_patterns(s, each) && m.compiled.compile({each.data(), each.size()}, with);
	return m.usable;
}

// The whole question: can this one be answered here? Reads variables, files and
// nothing else, and may be asked any number of times.
[[nodiscard]] bool decide(const runtime::shell_state& state, char** argv, environment& env,
                          settings& s) {
	s.real = real_grep(state);
	if (s.real == flavour::none || !read_options(s, argv) || !read_locale(env, s.real, s.utf8))
		return false;
	if (!env(s.real == flavour::bsd ? "GREP_OPTIONS" : "POSIXLY_CORRECT").empty())
		return false;
	if (s.paint != colour::never) {
		const std::string_view term = env("TERM");
		if (s.paint == colour::automatic && (term.empty() || term == "dumb"))
			s.paint = colour::never;
		else if (!env("GREP_COLOR").empty() || !env("GREP_COLORS").empty())
			return false;
	}
	if (s.no_patterns && s.count && s.real == flavour::gnu)
		return false;
	// It does not read its input then, and `-c` prints nothing.
	if (s.invert && s.real == flavour::gnu && s.patterns.view() == "\n" && !s.word && !s.whole_line)
		return false;
	if (!env.ok || !prepare(s))
		return false;
	if (s.no_patterns)
		return true;
	const grep::regex& r = remembered().compiled;
	if (r.two_answers() && (s.only || s.paint != colour::never))
		return false;
	// The empty ones count among the 32 matches of a lot; see `print`.
	if (s.real == flavour::bsd && s.paint != colour::never && r.matches_empty() && !r.matches_all())
		return false;
	// Under -w: which of the words around an empty match is looked at; what is
	// a word where bytes that are no character are taken by a `.`; and where GNU
	// grep looks for a shorter match than the longest, which in the second match
	// of a line is at the wrong place.
	return !s.word || (!r.matches_empty() && !(s.utf8 && r.takes_high()) &&
	                   (s.real == flavour::bsd || r.fixed_length() ||
	                    (!s.only && s.paint == colour::never)));
}

// --- reading and printing ---------------------------------------------------

constexpr std::string_view kStdinName = "(standard input)";

[[nodiscard]] bool is_utf8(const char* p, const char* end) noexcept {
	while (p < end) {
		std::uint64_t eight = 0;
		if (end - p >= 8) {
			std::memcpy(&eight, p, 8);
			if ((eight & 0x8080808080808080U) == 0) {
				p += 8;
				continue;
			}
		}
		const grep::decoded d = grep::decode_utf8(p, end);
		if (d.size == 0)
			return false;
		p += d.size;
	}
	return true;
}

[[nodiscard]] bool is_ascii(const char* p, const char* end) noexcept {
	unsigned char all = 0;
	for (; p < end; ++p)
		all |= static_cast<unsigned char>(*p);
	return all < 0x80;
}

class search {
public:
	search(runtime::shell_state& state, const runtime::builtin_context& ctx, const settings& s)
		: _state(state), _ctx(ctx), _s(s), _memory(remembered()), _regex(_memory.compiled) {
		_gnu = s.real == flavour::gnu;
		_paint = s.paint == colour::always ||
		         (s.paint == colour::automatic && ctx.stdout_is_terminal());
		_context = s.context && (_gnu || s.before + s.after != 0);
		_named = s.prefix == names::always ||
		         (s.prefix == names::by_count && s.operands.size() > 1);
		_quiet = s.quiet || s.count || s.list != listing::none;
		_first_only = s.quiet || s.list != listing::none;
		_prefixed = _named || s.number;
		if (ctx.capture == nullptr && ::fstat(STDOUT_FILENO, &_out) != 0)
			_out.st_mode = 0;
	}

	[[nodiscard]] int run() {
		if (_s.operands.empty())
			one(STDIN_FILENO, "-");
		for (const char* const name : _s.operands) {
			if (std::string_view{name} == "-") {
				one(STDIN_FILENO, name);
			} else {
				// A fifo's open waits for its writer, and Ctrl-C ends the wait.
				int fd = -1;
				do
					fd = ::open(name, O_RDONLY | O_CLOEXEC);
				while (fd < 0 && errno == EINTR && !interrupted());
				if (fd < 0 && errno == EINTR) {
					_interrupted = true;
					break;
				}
				if (fd < 0) {
					complain(name, std::strerror(errno));
					continue;
				}
				one(fd, name);
				::close(fd);
			}
			if (_stop)
				break;
		}
		if (_interrupted)
			return 128 + SIGINT;
		if (_broken)
			return 2;
		if (_error && !(_s.quiet && _matched))
			return 2;
		return _matched ? 0 : 1;
	}

private:
	// --- messages

	void say(std::string_view a, const char* b, const char* c) {
		// GNU's error() empties standard output first, BSD's warn() does not.
		if (_gnu)
			(void)_ctx.flush();
		std::fprintf(stderr, "grep: %.*s%s%s\n", static_cast<int>(a.size()), a.data(), b, c);
	}
	void complain(const char* name, const char* why) {
		_error = true;
		if (!_s.silent)
			say(name, ": ", why);
	}

	// --- output

	void put(const char* data, std::size_t size) {
		if (!_broken && !out_write(data, size)) {
			_broken = _stop = true;
			const char* const words = _gnu ? "write error" : "stdout";
			if (errno == EPIPE)
				runtime::note_broken_pipe(words);
			else
				say(words, ": ", std::strerror(errno));
		}
	}
	void put(std::string_view text) { put(text.data(), text.size()); }

	void painted(std::string_view with, std::string_view text) {
		if (_paint && _gnu) {
			put("\33[");
			put(with);
			put("m\33[K");
		}
		put(text);
		if (_paint && _gnu)
			put("\33[m\33[K");
	}

	[[nodiscard]] std::string_view shown() const noexcept {
		return _name == "-" ? kStdinName : _name;
	}

	void head(const char* at, char separator) {
		if (_named) {
			painted("35", shown());
			painted("36", {&separator, 1});
		}
		if (_s.number) {
			_line_number += static_cast<unsigned long>(std::count(_counted, at, '\n'));
			_counted = at;
			char digits[24];
			char* p = digits + sizeof digits;
			unsigned long n = _line_number + 1;
			do
				*--p = static_cast<char>('0' + n % 10);
			while ((n /= 10) != 0);
			painted("32", {p, static_cast<std::size_t>(digits + sizeof digits - p)});
			painted("36", {&separator, 1});
		}
	}

	// GNU prints no line, and no match, that is not text in its encoding.
	[[nodiscard]] bool printable(const char* from, const char* to) {
		if (!_gnu || _s.text || !_s.utf8 || is_utf8(from, to))
			return true;
		_not_text = true;
		return false;
	}

	// One line, its '\n' at `end`. `_last_out` moves past it, and stays where it
	// is for one that is not shown, which is why GNU puts a `--` there.
	void print(const char* from, const char* end, char separator) {
		const bool selected = separator == ':';
		// Whether the line has matches to show: a selected one does unless -v
		// chose it, and then GNU's context lines do.
		const bool matches = selected != _s.invert && (selected || _gnu);
		if (!_s.only && !printable(from, end))
			return;
		if (!_s.only)
			head(from, separator);
		const char* shown_to = from;
		if (matches && (_s.only || _paint)) {
			const line in{from, end};
			next_match state{in, from};
			const char* begin = nullptr;
			const char* to = nullptr;
			unsigned shown = 0;
			while (!_stop && another(state, begin, to)) {
				// BSD grep collects 32 matches at a time and prints the line for
				// each such lot, the name and the number before the first only.
				if (!_gnu && !_s.only && shown++ == 32) {
					put(shown_to, static_cast<std::size_t>(end + 1 - shown_to));
					shown_to = from;
					shown = 1;
				}
				if (_s.only) {
					if (!printable(begin, to))
						return;
					head(from, separator);
				} else {
					put(shown_to, static_cast<std::size_t>(begin - shown_to));
				}
				if (_paint)
					put("\33[01;31m\33[K");
				put(begin, static_cast<std::size_t>(to - begin));
				if (_paint)
					put("\33[m\33[K");
				if (_s.only)
					put("\n", 1);
				shown_to = to;
			}
		}
		if (!_s.only)
			put(shown_to, static_cast<std::size_t>(end + 1 - shown_to));
		_last_out = end + 1;
		if (_s.line_buffered)
			(void)_ctx.flush();
	}

	// --- the matches in one line

	struct next_match {
		line in;
		const char* from;
		bool first = true;
	};
	// The next that is not empty.
	[[nodiscard]] bool another(next_match& at, const char*& begin, const char*& end) {
		// BSD grep takes an empty pattern of a list as the answer for the line,
		// and then has no match in it to show.
		if (_s.no_patterns || (!_gnu && _regex.matches_all()))
			return false;
		while (at.from <= at.in.end) {
			if (!(_gnu ? _regex.span(at.in, at.from, false, begin, end)
			           : bsd_span(at.in, at.from, begin, end, at.first)))
				return false;
			at.first = false;
			if (begin != end) {
				at.from = end;
				return true;
			}
			const unsigned size =
				_s.utf8 ? grep::decode_utf8(end, at.in.end).size : 1;
			at.from = end + (size == 0 ? 1 : size);
		}
		return false;
	}

	// BSD grep's `procline` for one pattern list: a call of regexec from
	// `from`, and under -w another from one past the start of what was no word -
	// until there was one: after that, the next that is no word ends the line.
	[[nodiscard]] bool bsd_span(const line& in, const char* from, const char*& begin,
	                            const char*& end, bool first = true) {
		for (; from <= in.end; from = begin + 1) {
			if (!bsd_match(in, from, begin, end))
				return false;
			if (!_s.word)
				return true;
			if ((begin == in.begin || !word_before(in, begin)) &&
			    (end == in.end || !word_at(end, in.end)))
				return true;
			if (!first)
				return false;
		}
		return false;
	}
	// Whether the character at p, or the one that ends there, belongs to a word.
	// What is no character does, unless nothing before it is one either.
	[[nodiscard]] bool word_at(const char* p, const char* end) const noexcept {
		const auto byte = static_cast<unsigned char>(*p);
		if (byte < 0x80)
			return byte == '_' || unicode::is_alnum(byte);
		if (!_s.utf8)
			return false;
		const grep::decoded d = grep::decode_utf8(p, end);
		return d.size == 0 || unicode::is_alnum(d.cp);
	}
	[[nodiscard]] bool word_before(const line& in, const char* p) const noexcept {
		if (!_s.utf8)
			return word_at(p - 1, p);
		for (const char* at = p - 1;; --at) {
			const auto byte = static_cast<unsigned char>(*at);
			// Its own character, or one that is cut short.
			const unsigned size = byte < 0x80 ? 1 : byte >= 0xC2 && byte <= 0xF4 ? 2 + (byte >= 0xE0) + (byte >= 0xF0) : 0;
			if (size > p - at)
				return true;
			if (size != 0 && (size == 1 || grep::decode_utf8(at, p).size != 0))
				return word_at(at, p);
			if (at == in.begin)
				return false;
		}
	}
	// One regexec: the C library's own, which is BSD grep's matcher, wherever
	// it is not sure to say what the standard does. For a pattern with choices
	// or repetitions it does not always find the leftmost match, or the longest
	// (`c.[ae][^bd]b+.{1,3}` in `ccecbe bbabe`). And for two kinds of line. One that is not UTF-8: regexec gives up at the first byte
	// it cannot decode, and how far it reads before it knows its answer is not
	// ours to guess. And one that is not ASCII, in a file with a NUL: BSD grep
	// reads such a file in the C locale with a pattern compiled in UTF-8.
	[[nodiscard]] bool bsd_match(const line& in, const char* from, const char*& begin,
	                             const char*& end) {
		if (_s.utf8 && in.begin != _checked) {
			_checked = in.begin;
			_checked_ok = _as_bytes ? is_ascii(in.begin, in.end) : is_utf8(in.begin, in.end);
		}
		if ((!_s.utf8 || _checked_ok) && _regex.plain()) {
			// Half way into a character.
			if (_s.utf8 && !_as_bytes && from != in.end && (static_cast<unsigned char>(*from) & 0xC0) == 0x80)
				return false;
			return _regex.span(in, from, from != in.begin, begin, end);
		}
#if defined(__APPLE__)
		if ((!_memory.system_ready || _memory.system_reads_bytes != _as_bytes ||
		     (!_memory.system_finds && (_s.only || _paint))) && !build_system())
			return false;
		bool found = false;
		const locale_t before = _as_bytes || !_s.utf8 ? nullptr : ::uselocale(_memory.unicode);
		for (const regex_t& one : _memory.system) {
			regmatch_t at{.rm_so = from - in.begin, .rm_eo = in.end - in.begin};
			if (::regexec(&one, in.begin, 1, &at,
			              REG_STARTEND | (from != in.begin ? REG_NOTBOL : 0)) != 0)
				continue;
			if (_s.whole_line && (at.rm_so != 0 || at.rm_eo != in.end - in.begin))
				continue;
			const char* const b = in.begin + at.rm_so;
			const char* const e = in.begin + at.rm_eo;
			if (!found || b < begin || (b == begin && e > end)) {
				begin = b;
				end = e;
			}
			found = true;
		}
		if (before != nullptr)
			(void)::uselocale(before);
		return found;
#else
		return false;
#endif
	}
#if defined(__APPLE__)
	[[nodiscard]] bool build_system() {
		if (_memory.unicode == nullptr)
			_memory.unicode = ::newlocale(LC_CTYPE_MASK, "en_US.UTF-8", nullptr);
		if (_memory.unicode == nullptr)
			return false;
		_memory.drop_system();
		// The text is read in the locale of the thread that compiled the pattern:
		// lesh's own is C.
		const locale_t before = _as_bytes || !_s.utf8 ? nullptr : ::uselocale(_memory.unicode);
		int flags = REG_ENHANCED | (_s.ignore_case ? REG_ICASE : 0);
		if (_s.syntax == syntax_kind::extended)
			flags |= REG_EXTENDED;
		else if (_s.syntax == syntax_kind::fixed)
			flags = REG_LITERAL | (_s.ignore_case ? REG_ICASE : 0);
		// Where BSD grep does not ask where the match is, regexec stops at the
		// first character that decides it - before a byte it cannot decode.
		if (!_s.only && !_paint && !_s.word && !_s.whole_line)
			flags |= REG_NOSUB;
		std::string_view rest = _s.patterns;
		while (!rest.empty()) {
			const std::size_t end = rest.find('\n');
			const tl::nul_terminated text{rest.substr(0, end)};
			rest.remove_prefix(end + 1);
			regex_t one;
			int refused = 0;
			if (_as_bytes) {
				// Characters for the pattern, bytes for the text.
				tl::vector<wchar_t> wide;
				const char* p = text.c_str();
				const char* const last = p + std::strlen(p);
				while (p < last) {
					const grep::decoded d = grep::decode_utf8(p, last);
					wide.push_back(static_cast<wchar_t>(d.cp));
					p += d.size == 0 ? 1 : d.size;
				}
				wide.push_back(L'\0');
				refused = ::regwcomp(&one, wide.data(), flags);
			} else {
				refused = ::regcomp(&one, text.c_str(), flags);
			}
			if (refused == 0)
				_memory.system.push_back(one);
		}
		if (before != nullptr)
			(void)::uselocale(before);
		_memory.system_ready = true;
		_memory.system_reads_bytes = _as_bytes;
		_memory.system_finds = (flags & REG_NOSUB) == 0;
		return true;
	}
#endif

	// --- lines

	[[nodiscard]] bool find(const char* p, const char* end, line& out) {
		if (_s.no_patterns)
			return false;
		if (_as_bytes && !_regex.matches_all()) {
			// Our matcher's no is not an answer here.
			for (; p < end; p = out.end + 1) {
				out = {p, next_line(p, end) - 1};
				const char* b = nullptr;
				const char* e = nullptr;
				if (bsd_span(out, p, b, e))
					return true;
			}
			return false;
		}
		const bool sure = !_s.word && (!_s.whole_line || _regex.plain());
		while (p < end && _regex.find(p, end, out)) {
			if (_gnu || (sure && !_s.utf8) || _regex.matches_all())
				return true;
			if (sure && is_utf8(out.begin, out.end))
				return true;
			const char* b = nullptr;
			const char* e = nullptr;
			if (bsd_span(out, out.begin, b, e))
				return true;
			p = out.end + 1;
		}
		return false;
	}

	void print_pending(const char* limit) {
		if (_last_out == nullptr)
			_last_out = _begin;
		for (; _pending > 0 && _last_out < limit && !_stop; --_pending) {
			const char* const end = next_line(_last_out, limit) - 1;
			print(_last_out, end, '-');
		}
	}
	[[nodiscard]] static const char* next_line(const char* p, const char* end) noexcept {
		return static_cast<const char*>(
		           std::memchr(p, '\n', static_cast<std::size_t>(end - p))) + 1;
	}

	// The lines [from, to) are selected: one, or a run of them under -v.
	void select(const char* from, const char* to) {
		if (!_silent && _pending > 0)
			print_pending(from);
		if (!_silent && _context) {
			const char* const floor = _last_out != nullptr ? _last_out : _begin;
			const char* p = from;
			for (long i = 0; i < _s.before && p > floor; ++i)
				do
					--p;
				while (p[-1] != '\n');
			if (_used && p != _last_out) {
				painted("36", "--");
				put("\n", 1);
			}
			while (p < from) {
				const char* const next = next_line(p, from);
				print(p, next - 1, '-');
				p = next;
			}
		}
		const char* p = from;
		if (!_silent && _left < 0 && !_prefixed && !_paint && !_s.only && !_s.line_buffered &&
		    (!_gnu || _s.text || !_s.utf8 || is_utf8(from, to))) {
			// Nothing to say about any one of them.
			put(from, static_cast<std::size_t>(to - from));
			_last_out = to;
			++_selected;
			p = to;
		} else {
			while (p < to && _left != 0 && !_stop) {
				const char* const next = next_line(p, to);
				if (!_silent)
					print(p, next - 1, ':');
				if (_left > 0)
					--_left;
				++_selected;
				p = next;
			}
		}
		_after_last = p;
		_pending = _silent ? 0 : _s.after;
		_used = _used || _gnu || !_silent;
	}

	// A block of whole lines. Stops early once nothing more can be learnt.
	void block(const char* p, const char* end) {
		while (p < end && !_stop) {
			line hit;
			const bool found = find(p, end, hit);
			if (_s.invert) {
				const char* const to = found ? hit.begin : end;
				const bool some = p < to;
				if (some)
					select(p, to);
				p = found ? hit.end + 1 : end;
				if (!some)
					continue;
			} else {
				if (!found)
					break;
				select(hit.begin, hit.end + 1);
				p = hit.end + 1;
			}
			if (_left == 0 || _done_at_first)
				break;
		}
	}

	// --- one input

	[[nodiscard]] bool interrupted() const {
		return _state.signals().pending(SIGINT) &&
		       (_state.interactive() || _state.signals().catches(SIGINT));
	}
	[[nodiscard]] ssize_t read_block(int fd, char* into, std::size_t size) {
		for (;;) {
			if (runtime::hung_up())
				return 0;
			// With a trap too: the real one, in the same process group, would be
			// gone, and the trap runs when this returns.
			if (interrupted()) {
				_interrupted = _stop = true;
				return 0;
			}
			// A prompt's shell goes on turning while a pipe or a terminal has
			// nothing to say; what is found so far is shown first.
			if (!_regular) {
				if (_ctx.stdout_is_terminal())
					(void)_ctx.flush();
				_state.cooperation().await_readable(fd);
				// A handler does not end a read, and it does end a poll.
				if (!_state.interactive() && _state.signals().catches(SIGINT)) {
					pollfd one{.fd = fd, .events = POLLIN, .revents = 0};
					(void)::poll(&one, 1, -1);
				}
				if (interrupted())
					continue;
			}
			const ssize_t got = ::read(fd, into, size);
			answer_stray_sigpipe();
			if (got < 0 && errno == EINTR)
				continue;
			return got;
		}
	}

	void one(int fd, const char* name) {
		_name = name;
		_line_number = 0;
		_selected = 0;
		_pending = 0;
		_left = _s.max;
		_silent = _quiet;
		// BSD's -L reads on to the end, which shows on standard input.
		_done_at_first = _first_only && (_gnu || _s.quiet || fd != STDIN_FILENO ||
		                                 _s.list != listing::not_matching);
		_not_text = _as_bytes = _was_binary = false;
		_last_out = nullptr;
		_checked = nullptr;
		_after_last = nullptr;
		struct stat st {};
		const bool known = ::fstat(fd, &st) == 0;
		_regular = known && S_ISREG(st.st_mode);
		_start_of_input = _regular && fd == STDIN_FILENO ? ::lseek(fd, 0, SEEK_CUR) : 0;
		if (_gnu && !_quiet && _s.max != 1 && _regular && S_ISREG(_out.st_mode) &&
		    st.st_ino == _out.st_ino && st.st_dev == _out.st_dev) {
			_error = true;
			if (!_s.silent)
				say(shown(), ": input file is also the output", "");
			return;
		}
		const bool counted = scan(fd, name, st);
		if (_interrupted || _broken)
			return;
		if (counted) {
			if (_selected != 0)
				_matched = true;
			if (_s.count && !_s.quiet) {
				if (_named) {
					painted("35", shown());
					painted("36", ":");
				}
				char digits[32];
				const int size = std::snprintf(digits, sizeof digits, "%ld\n", _selected);
				put(digits, static_cast<std::size_t>(size));
			}
			if (!_s.quiet && _s.list != listing::none &&
			    (_selected != 0) == (_s.list == listing::matching)) {
				painted("35", shown());
				put("\n", 1);
			}
			if (_s.line_buffered)
				(void)_ctx.flush();
		}
		if (_s.quiet && _matched && _gnu)
			_stop = true;
	}

	// False when the input could not be read and the real one says nothing more
	// about it.
	[[nodiscard]] bool scan(int fd, const char* name, const struct stat& st) {
		const std::size_t unit = _gnu ? 96 * 1024 : 32 * 1024;
		tl::vector<char>& buffer = _memory.buffer;
		if (buffer.size() < unit + 16)
			buffer.resize(unit + 16);
		buffer[0] = '\n';  // what is before every first line
		std::size_t from = 1;   // the first byte still wanted
		std::size_t size = 0;   // how many are
		std::size_t rest = 0;   // of them, the unfinished line at the end
		bool binary = false, first = true;
		off_t read_so_far = 0;
		off_t taken = 0;  // to the end of the last line selected
		for (;; first = false) {
			// What BSD's reads after the first are does not show, unless
			// someone reads on after us.
			const std::size_t wanted =
				first || _gnu || !_regular || fd == STDIN_FILENO ? unit : 4 * unit;
			if (from != 1) {
				std::memmove(buffer.data() + 1, buffer.data() + from, size);
				from = 1;
			}
			if (buffer.size() < size + wanted + 2) {
				buffer.resize(std::max(size + wanted + 2, buffer.size() * 2));
			}
			char* const base = buffer.data();
			_begin = base + 1;
			_counted = _begin;
			_checked = nullptr;
			if (_last_out != nullptr)
				_last_out = _begin;
			const ssize_t got = read_block(fd, base + 1 + size, wanted);
			if (_interrupted)
				return false;
			if (got < 0) {
				complain(name, std::strerror(errno));
				if (first && !_gnu)
					return false;
				break;
			}
			if (got == 0)
				break;
			read_so_far += got;
			char* const fresh = base + 1 + size;
			char* const end = fresh + got;
			if ((first || _gnu) && !binary && (!_s.text || (!_gnu && _s.utf8)) &&
			    (std::memchr(fresh, '\0', static_cast<std::size_t>(got)) != nullptr ||
			     (first && _gnu && has_hole(fd, st, got)))) {
				_as_bytes = !_gnu && _s.utf8;
				binary = !_s.text;
			}
			if (binary && !_was_binary) {
				_was_binary = true;
				_binary_from = _selected;
				if (!_s.count || _s.quiet) {
					_done_at_first = true;
					_silent = true;
				}
			}
			// GNU grep reads a NUL as the end of a line once there is one.
			if (binary && _gnu)
				std::replace(fresh, end, '\0', '\n');
			// The last '\n'; what is after it waits for the rest of its line.
			char* limit = end;
			while (limit != fresh && limit[-1] != '\n')
				--limit;
			char* const lines = fresh - rest;
			if (limit == fresh) {
				rest += static_cast<std::size_t>(got);
				size += static_cast<std::size_t>(got);
				continue;
			}
			rest = static_cast<std::size_t>(end - limit);
			_after_last = nullptr;
			block_and_pending(lines, limit);
			if (_after_last != nullptr)
				taken = read_so_far - (end - _after_last);
			if (_stop || (_left == 0 && _pending == 0) || (_done_at_first && _selected > (binary ? _binary_from : 0))) {
				finish(fd, taken);
				return report(binary);
			}
			// The lines a match in the next block may want before it.
			const char* keep = limit;
			for (long i = 0; i < _s.before && keep > _begin && keep != _last_out; ++i)
				do
					--keep;
				while (keep[-1] != '\n');
			if (keep != _last_out)
				_last_out = nullptr;
			if (_s.number) {
				_line_number += static_cast<unsigned long>(std::count(_counted, keep, '\n'));
				_counted = keep;
			}
			from = static_cast<std::size_t>(keep - base);
			size = static_cast<std::size_t>(end - keep);
		}
		if (rest != 0 && !_stop) {
			char* const base = buffer.data();
			char* const end = base + 1 + size;
			*end = '\n';
			block_and_pending(end - rest, end + 1);
		}
		return report(binary);
	}
	void block_and_pending(const char* from, const char* limit) {
		if (_left != 0)
			block(from, limit);
		if (_pending > 0 && !_stop)
			print_pending(limit);
	}
	[[nodiscard]] bool report(bool binary) {
		if (_broken || _s.count || _quiet)
			return true;
		if (_gnu) {
			if (_not_text || (binary && _selected > _binary_from))
				say(shown(), ": binary file matches", "");
		} else if (binary && _selected > 0) {
			put("Binary file ");
			put(shown());
			put(" matches\n");
		}
		return true;
	}
	// A hole in a file is NULs that are not read yet.
	[[nodiscard]] static bool has_hole(int fd, const struct stat& st, ssize_t got) noexcept {
#if defined(SEEK_HOLE)
		if (!S_ISREG(st.st_mode) || got >= st.st_size)
			return false;
		const off_t at = ::lseek(fd, 0, SEEK_CUR);
		if (at < 0 || at >= st.st_size)
			return false;
		const off_t hole = ::lseek(fd, at, SEEK_HOLE);
		(void)::lseek(fd, at, SEEK_SET);
		return hole >= 0 && hole < st.st_size;
#else
		(void)fd, (void)st, (void)got;
		return false;
#endif
	}
	// Where standard input is left: GNU puts it back to the end of the last
	// line it took when -m ended it.
	void finish(int fd, off_t taken) const noexcept {
		if (_gnu && fd == STDIN_FILENO && _left == 0 && _regular) {
			const off_t now = ::lseek(fd, 0, SEEK_CUR);
			if (now >= 0)
				(void)::lseek(fd, _start_of_input + taken, SEEK_SET);
		}
	}

	runtime::shell_state& _state;
	const runtime::builtin_context& _ctx;
	const settings& _s;
	memory& _memory;
	grep::regex& _regex;
	struct stat _out {};

	bool _gnu = false, _paint = false, _named = false, _prefixed = false;
	bool _context = false;     // a gap between two lines shows as a `--`
	bool _quiet = false;       // no line is ever printed
	bool _first_only = false;  // one selected line answers for a file
	// Of the current file:
	std::string_view _name;
	bool _regular = false;
	bool _silent = false, _done_at_first = false, _not_text = false;
	bool _was_binary = false;
	bool _as_bytes = false;  // BSD, and there is a NUL in it
	unsigned long _line_number = 0;      // lines before `_counted`
	const char* _counted = nullptr;
	const char* _begin = nullptr;        // the buffer's first line
	const char* _last_out = nullptr;     // past the last line printed, if it is here
	const char* _after_last = nullptr;   // past the last line selected
	const char* _checked = nullptr;      // the line `_checked_ok` is about
	bool _checked_ok = false;
	long _selected = 0, _binary_from = 0, _pending = 0, _left = -1;
	off_t _start_of_input = 0;
	// Of the whole run:
	bool _used = false;        // a line has been printed, so a gap shows
	bool _matched = false, _error = false;
	bool _stop = false, _broken = false, _interrupted = false;
};

} // namespace

bool grep_declines(const runtime::shell_state& state, char** argv,
                   std::span<const std::string_view> assignments) {
	for (const std::string_view one : assignments)
		if (one.starts_with("PATH=") || one.starts_with("PATH+"))
			return true;
	settings s;
	environment env{state, assignments, true};
	if (!decide(state, argv, env, s))
		return true;
	// `grep x` at a prompt reads the terminal: the external has the job
	// control that wants.
	if (state.interactive() && ::isatty(STDIN_FILENO) != 0) {
		if (s.operands.empty())
			return true;
		for (const char* const name : s.operands)
			if (std::string_view{name} == "-")
				return true;
	}
	return false;
}

runtime::builtin_result builtin_grep(runtime::shell_state& state,
                                     const runtime::builtin_context& ctx, char** argv) {
	const output_scope output{ctx};
	settings s;
	environment env{state, {}, false};
	if (!decide(state, argv, env, s)) {
		// Something changed between the question and the call - a pattern file,
		// rewritten by a redirection of this very command.
		std::fprintf(stderr, "grep: the pattern changed while the command started\n");
		return {2};
	}
	const int status = search{state, ctx, s}.run();
	memory& m = remembered();
	if (m.buffer.capacity() > 512 * 1024)
		m.buffer = {};
	return {status};
}

void usage_grep(const args::sink& out) {
	out("usage: grep [-EFGacHhiLlnoqsvwx] [-A num] [-B num] [-C num] [-m num] [-e pattern]\n"
	    "            [-f file] [--color[=when]] [--line-buffered] [pattern] [file ...]\n"
	    "Any other option, and a pattern lesh does not match itself, runs the grep in PATH.\n");
}

} // namespace lesh::leshnici::coreutils
