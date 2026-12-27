#include "runtime/prompt_escapes.h"

#include "leshtl/decimal.h"
#include "runtime/bash_tables.h"
#include "runtime/expander.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_options.h"
#include "runtime/zsh_tables.h"
#include "substrate/grapheme.h"
#include "substrate/measure.h"
#include "substrate/numeric.h"
#include "substrate/stack_room.h"

#include <pwd.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <ctime>

namespace lesh::runtime {

namespace {

// --- Paths -------------------------------------------------------------------

// zsh's promptpath: the path, `~`-contracted when asked, then `npath` trailing
// components (or, negative, leading ones). Zero is the whole of it. Ported
// line for line, so `%2/` of `/usr` is `usr` here too.
void put_path(const prompt_facts& facts, int npath, bool tilde, tl::string& out) {
	const std::string_view pwd = facts.pwd;
	const std::string_view name = facts.home_name;
	char contracted[4096];
	std::string_view path = pwd;
	if (tilde && under_directory(pwd, facts.home) &&
	    pwd.size() - facts.home.size() + name.size() + 1 <= sizeof(contracted)) {
		contracted[0] = '~';
		char* const end = std::copy(name.begin(), name.end(), contracted + 1);
		const std::string_view rest = pwd.substr(facts.home.size());
		std::memcpy(end, rest.data(), rest.size());
		path = std::string_view{contracted, name.size() + rest.size() + 1};
	}
	if (npath == 0 || path.empty()) {
		out.append(path);
		return;
	}
	if (npath > 0) {
		std::size_t at = path.size();
		for (; at > 0; --at) {
			if (at < path.size() && path[at] == '/' && --npath == 0) {
				++at;
				break;
			}
		}
		if (at != 0 && at < path.size() && path[at] == '/' && at + 1 < path.size())
			++at;
		out.append(path.substr(at));
		return;
	}
	std::size_t at = 1;
	for (; at < path.size(); ++at)
		if (path[at] == '/' && ++npath == 0)
			break;
	out.append(path.substr(0, at));
}

// zsh's count for %(c..), %(/..) and friends: the elements of the path past
// the root - `/` is none, `/a` one - with a `~` that contracted `$HOME`
// counting as one.
[[nodiscard]] int path_elements(std::string_view pwd, std::string_view home, bool tilde) noexcept {
	int n = 0;
	std::string_view rest = pwd;
	if (tilde && under_directory(pwd, home)) {
		++n;
		rest = pwd.substr(home.size());
	}
	if (!rest.empty() && rest[0] == '/' && rest.size() > 1)
		++n;
	for (std::size_t i = 1; i < rest.size(); ++i)
		if (rest[i] == '/')
			++n;
	return n;
}

// --- Colours -----------------------------------------------------------------

void put_number(tl::string& out, std::int64_t value) {
	out.append(tl::decimal{value}.view());
}

// `%F{spec}`/`%K{spec}`: a name, 0-255, or `#rrggbb`/`#rgb`. What zsh does not
// know is the default colour, as zsh writes it.
void put_color(std::string_view spec, bool foreground, tl::string& out) {
	static constexpr std::string_view kNames[] = {"black", "red",     "green", "yellow",
	                                              "blue",  "magenta", "cyan",  "white"};
	const int base = foreground ? 30 : 40;
	out.append("\x1b[");
	if (!spec.empty() && spec[0] == '#') {
		const std::string_view hex = spec.substr(1);
		const bool ok = (hex.size() == 6 || hex.size() == 3)
		                && scan_digits(hex, 16, UINT64_MAX).consumed == hex.size();
		if (ok) {
			const std::size_t width = hex.size() / 3;
			put_number(out, base + 8);
			out.append(";2");
			for (std::size_t c = 0; c < 3; ++c) {
				const std::uint64_t value = scan_digits(hex.substr(c * width, width), 16, 255).value;
				out.push_back(';');
				put_number(out, static_cast<std::int64_t>(width == 1 ? value * 17 : value));
			}
			out.push_back('m');
			return;
		}
	}
	int number = -1;
	if (const numeric_result parsed = parse_integer(spec, numeric_site::prompt_argument);
	    parsed.status == numeric_parse::ok && parsed.value <= 255)
		number = static_cast<int>(parsed.value);
	else if (!spec.empty() && spec[0] >= '0' && spec[0] <= '9')
		number = 256;   // a number past the palette: the default, as zsh writes it
	for (int i = 0; number < 0 && i < 8; ++i)
		if (spec == kNames[i])
			number = i;
	if (number < 0 || number > 255) {
		put_number(out, base + 9);
	} else if (number < 8) {
		put_number(out, base + number);
	} else if (number < 16) {
		put_number(out, base + 60 + number - 8);
	} else {
		put_number(out, base + 8);
		out.append(";5;");
		put_number(out, number);
	}
	out.push_back('m');
}

// --- Truncation --------------------------------------------------------------

// `text` cut to `width` columns with `marker` where the cut is, zsh's `%N<`
// (`left`: the end is kept) and `%N>`. Escape sequences are never cut: every
// one is kept where it was, so a colour set inside the cut part still applies
// and a reset after it still resets.
void put_truncated(std::string_view text, int width, std::string_view marker, bool left,
                   tl::string& out) {
	const grapheme::width_policy& policy = grapheme::default_width_policy;
	const int total = grapheme::display_width(text, policy);
	if (total <= width) {
		out.append(text);
		return;
	}
	const int marker_width = grapheme::display_width(marker, policy);
	const int room = width > marker_width ? width - marker_width : 0;
	// Columns to drop from the front (`left`) or to keep from it (`right`).
	const int threshold = left ? total - room : room;
	int seen = 0;
	bool marked = false;
	std::size_t i = 0;
	while (i < text.size()) {
		if (static_cast<unsigned char>(text[i]) == 0x1B) {
			const std::size_t length = grapheme::measure_detail::escape_length(text, i);
			if (length != 0) {
				out.append(text.substr(i, length));
				i += length;
				continue;
			}
		}
		const std::size_t end = grapheme::next_boundary(text, i);
		const std::string_view cluster = text.substr(i, end - i);
		const int w = grapheme::cluster_width(cluster, policy);
		if (left) {
			if (seen >= threshold) {
				if (!marked) {
					out.append(marker);
					marked = true;
				}
				out.append(cluster);
			}
		} else if (seen + w <= threshold) {
			out.append(cluster);
		} else if (!marked) {
			out.append(marker);
			marked = true;
		}
		seen += w;
		i = end;
	}
	if (!marked)
		out.append(marker);
}

// --- Time --------------------------------------------------------------------

} // namespace

// One conversion of zsh's ztrftime that strftime does not have or spells
// differently: %f %K %L (unpadded day and hours), `%N.` and %N (fractions of
// the second), and `-` before any conversion to drop its padding.
void put_time(std::string_view format, const std::tm& tm, long nanoseconds, tl::string& out) {
	for (std::size_t i = 0; i < format.size(); ++i) {
		if (format[i] != '%' || i + 1 >= format.size()) {
			out.push_back(format[i]);
			continue;
		}
		++i;
		bool strip = false;
		if (format[i] == '-' && i + 1 < format.size()) {
			strip = true;
			++i;
		}
		int digits = -1;
		if (const digit_run run = scan_digits(format.substr(i), 10, 9); run.consumed != 0) {
			const std::size_t end = i + run.consumed;
			if (end < format.size() && format[end] == '.') {
				digits = static_cast<int>(run.value);
				i = end;
			}
		}
		const char c = format[i];
		const int hour12 = tm.tm_hour % 12 == 0 ? 12 : tm.tm_hour % 12;
		switch (c) {
			case 'f': put_number(out, tm.tm_mday); continue;
			case 'K': put_number(out, tm.tm_hour); continue;
			case 'L': put_number(out, hour12); continue;
			case '.':
			case 'N': {
				const int want = c == 'N' ? 9 : digits < 0 ? 3 : digits;
				// Rounded, but never up to the next second.
				long unit = 1;
				for (int d = 9; d > want; --d)
					unit *= 10;
				long value = std::min((nanoseconds + unit / 2) / unit, 1'000'000'000 / unit - 1);
				char buf[10];
				for (int d = want - 1; d >= 0; --d) {
					buf[d] = static_cast<char>('0' + value % 10);
					value /= 10;
				}
				out.append(std::string_view{buf, static_cast<std::size_t>(want)});
				continue;
			}
			default: break;
		}
		// Everything else is the C library's, one conversion at a time - with its
		// E, O, _ or 0 modifier when it has one.
		char spec[4] = {'%', c, '\0', '\0'};
		if ((c == 'E' || c == 'O' || c == '_' || c == '0') && i + 1 < format.size()) {
			spec[2] = format[++i];
		}
		char buf[128];
		const std::size_t n = std::strftime(buf, sizeof buf, spec, &tm);
		std::string_view got{buf, n};
		if (strip)
			while (got.size() > 1 && (got[0] == '0' || got[0] == ' '))
				got.remove_prefix(1);
		out.append(got);
	}
}

namespace {

// --- The renderer ------------------------------------------------------------

class renderer {
public:
	renderer(std::string_view text, const prompt_facts& facts, prompt_flags flags) noexcept
		: _text(text), _facts(facts), _flags(flags) {}

	void run(tl::string& out) { walk(true, '\0', false, out); }
	[[nodiscard]] prompt_attributes& attributes() noexcept { return _on; }

private:
	// THE ONE LOOP, zsh's putpromptchar: up to `end` at this level (the end of a
	// ternary's branch) or the end of the text, writing only when `print`. With
	// `region` it also stops, unconsumed, at the next truncation, which is
	// where the text a truncation governs ends.
	void walk(bool print, char end, bool region, tl::string& out) {
		// A ternary inside a ternary, thousands deep: the rest is not drawn.
		if (stack_room::low()) [[unlikely]]
			_at = _text.size();
		while (_at < _text.size()) {
			const char c = _text[_at];
			if (end != '\0' && c == end)
				return;
			if (c == '!' && _flags.bang) {
				++_at;
				if (_at < _text.size() && _text[_at] == '!') {
					++_at;
					if (print)
						out.push_back('!');
				} else if (print) {
					put_number(out, static_cast<std::int64_t>(_facts.history));
				}
				continue;
			}
			if (c != '%' || !_flags.percent) {
				if (print)
					out.push_back(c);
				++_at;
				continue;
			}
			const std::size_t start = _at++;
			if (!escape(print, end, region, start, out))
				return;
		}
	}

	// One `%` sequence, `_at` just past the `%`. False when the walk stops here:
	// a truncation met inside a truncated region, left for the region's owner.
	bool escape(bool print, char end, bool region, std::size_t start, tl::string& out) {
		bool minus = false;
		bool have_arg = false;
		int arg = 0;
		if (_at < _text.size() && _text[_at] == '-') {
			minus = true;
			++_at;
		}
		have_arg = read_number(arg);
		if (minus)
			arg = -arg;
		if (_at >= _text.size())
			return true;   // a trailing `%`: nothing, as in zsh
		const char e = _text[_at++];
		switch (e) {
			case '~': if (print) put_path(_facts, arg, true, out); return true;
			case '/':
			case 'd': if (print) put_path(_facts, arg, false, out); return true;
			case 'c':
			case '.': if (print) put_path(_facts, arg != 0 ? arg : 1, true, out); return true;
			case 'C': if (print) put_path(_facts, arg != 0 ? arg : 1, false, out); return true;
			case 'n': if (print) out.append(user()); return true;
			case 'm':
			case 'M': if (print) put_host(e == 'M' ? 0 : have_arg ? arg : 1, out); return true;
			case 'l':
			case 'y': if (print) put_tty(e == 'l', out); return true;
			case '#': if (print) out.push_back(euid() == 0 ? '#' : '%'); return true;
			case '?': if (print) put_number(out, _facts.status); return true;
			case 'j': if (print) put_number(out, static_cast<std::int64_t>(_facts.jobs)); return true;
			case 'L': if (print) put_number(out, _facts.shlvl); return true;
			case 'h':
			case '!': if (print) put_number(out, static_cast<std::int64_t>(_facts.history)); return true;
			case 'i': if (print) put_number(out, _facts.lineno); return true;
			case 'I': if (print) put_number(out, _facts.file_line); return true;
			case 'N': if (print) put_file(_facts.script, arg, out); return true;
			case 'x': if (print) put_file(_facts.file, arg, out); return true;
			case 'e': if (print) out.push_back('0'); return true;
			case 'v': if (print) out.append(psvar(have_arg ? arg : 1)); return true;
			case 'T': if (print) put_clock("%K:%M", out); return true;
			case 't':
			case '@': if (print) put_clock("%l:%M%p", out); return true;
			case '*': if (print) put_clock("%K:%M:%S", out); return true;
			case 'w': if (print) put_clock("%a %f", out); return true;
			case 'W': if (print) put_clock("%m/%d/%y", out); return true;
			case 'D': {
				std::string_view format = "%y-%m-%d";
				if (_at < _text.size() && _text[_at] == '{')
					format = braced();
				if (print)
					put_clock(format, out);
				return true;
			}
			case 'F':
			case 'K': {
				const bool fg = e == 'F';
				if (_at < _text.size() && _text[_at] == '{') {
					const std::string_view spec = braced();
					if (print)
						set_color(spec, fg, out);
				} else if (print) {
					const tl::decimal number{static_cast<std::int64_t>(arg)};
					set_color(number.view(), fg, out);
				}
				return true;
			}
			case 'f': if (print) set_color({}, true, out); return true;
			case 'k': if (print) set_color({}, false, out); return true;
			case 'B': if (print) out.append("\x1b[1m"), _on.bold = true, repeat(false, out); return true;
			case 'b': if (print) out.append("\x1b[0m"), _on.bold = false, repeat(false, out); return true;
			case 'U': if (print) out.append("\x1b[4m"), _on.underline = true; return true;
			case 'u': if (print) out.append("\x1b[24m"), _on.underline = false, repeat(true, out); return true;
			case 'S': if (print) out.append("\x1b[7m"), _on.standout = true; return true;
			case 's': if (print) out.append("\x1b[27m"), _on.standout = false, repeat(true, out); return true;
			case 'E': if (print) out.append("\x1b[K"); return true;
			case '%': if (print) out.push_back('%'); return true;
			case ')': if (print) out.push_back(')'); return true;
			case '{':
			case '}':
			case 'G':
				return true;   // zero-width markers: lesh measures escapes itself
			case '(':
				ternary(print, arg, out);
				return true;
			case '<':
			case '>':
			case '[':
				if (region) {
					_at = start;   // the next truncation ends this region
					return false;
				}
				truncation(print, end, e, arg, out);
				return true;
			default:
				return true;   // unknown: nothing, as in zsh
		}
	}

	// `%F` and `%K`, and with no spec `%f` and `%k`, remembered for `%b`.
	void set_color(std::string_view spec, bool foreground, tl::string& out) {
		const std::size_t from = out.size();
		put_color(spec, foreground, out);
		prompt_attributes::color& now = foreground ? _on.foreground : _on.background;
		now.size = 0;
		if (!spec.empty() && out.size() - from <= sizeof now.bytes) {
			now.size = static_cast<std::uint8_t>(out.size() - from);
			std::memcpy(now.bytes, out.data() + from, now.size);
		}
	}

	// zsh sets what `%` escapes have on again after `%b`, a reset, and also
	// after `%B`, `%u` and `%s`. It shows where a theme wrote a colour raw,
	// `%{$fg[red]%}`: the escapes' own wins from there on (#486).
	void repeat(bool bold, tl::string& out) const {
		if (bold && _on.bold)
			out.append("\x1b[1m");
		if (_on.standout)
			out.append("\x1b[7m");
		if (_on.underline)
			out.append("\x1b[4m");
		out.append({_on.foreground.bytes, _on.foreground.size});
		out.append({_on.background.bytes, _on.background.size});
	}

	[[nodiscard]] bool read_number(int& out) noexcept {
		const digit_run run = scan_digits(_text.substr(_at), 10, 100000);
		_at += run.consumed;
		if (run.consumed != 0)
			out = static_cast<int>(run.value);
		return run.consumed != 0;
	}

	// `{...}` at `_at`, consumed; its inside. Unterminated runs to the end.
	[[nodiscard]] std::string_view braced() noexcept {
		const std::size_t open = ++_at;
		std::size_t close = _text.find('}', open);
		if (close == std::string_view::npos)
			close = _text.size();
		_at = close < _text.size() ? close + 1 : close;
		return _text.substr(open, close - open);
	}

	// `%(x.true.false)`, `_at` just past the `(`. The number may come before
	// the `(` (`arg`) or after it. Both branches are walked whatever the
	// condition says, so a nested ternary's text is consumed either way; an
	// unknown condition prints neither, as in zsh.
	void ternary(bool print, int arg, tl::string& out) {
		bool minus = false;
		if (_at < _text.size() && _text[_at] == '-') {
			minus = true;
			++_at;
		}
		int inner = 0;
		if (read_number(inner))
			arg = minus ? -inner : inner;
		if (_at >= _text.size())
			return;
		const char condition = _text[_at++];
		if (_at >= _text.size())
			return;
		const char separator = _text[_at++];
		const int test = print ? evaluate(condition, arg, out) : -1;
		walk(print && test == 1, separator, false, out);
		if (_at < _text.size() && _text[_at] == separator)
			++_at;
		walk(print && test == 0, ')', false, out);
		if (_at < _text.size() && _text[_at] == ')')
			++_at;
	}

	// 1 true, 0 false, -1 not a condition zsh has.
	int evaluate(char condition, int arg, const tl::string& out) {
		switch (condition) {
			case 'c':
			case '.':
			case '~': return path_elements(_facts.pwd, _facts.home, true) >= arg;
			case '/':
			case 'C': return path_elements(_facts.pwd, _facts.home, false) >= arg;
			case 't': return clock().tm_min == arg;
			case 'T': return clock().tm_hour == arg;
			case 'd': return clock().tm_mday == arg;
			case 'D': return clock().tm_mon == arg;
			case 'w': return clock().tm_wday == arg;
			case '?': return _facts.status == arg;
			case '#': return euid() == arg;
			case '!': return euid() == 0;
			case 'j': return static_cast<std::int64_t>(_facts.jobs) >= arg;
			case 'L': return _facts.shlvl >= arg;
			case 'S': return _facts.seconds >= arg;
			case 'v': return static_cast<std::int64_t>(_facts.psvar_count) >= arg;
			case 'V': return !psvar(arg).empty();
			case '_':
			case 'e': return 0 >= arg;
			case 'l': {
				// Columns already on this line of the output.
				const std::string_view written = out.view();
				const std::size_t line = written.rfind('\n');
				const std::string_view tail =
					line == std::string_view::npos ? written : written.substr(line + 1);
				std::int64_t used = grapheme::display_width(tail);
				if (arg < 0)
					return _facts.columns - used >= -static_cast<std::int64_t>(arg) ? 1 : 0;
				return used >= arg;
			}
			default: return -1;
		}
	}

	// `%N<str<`, `%N>str>` and `%N[xstr]` (or `%[Nxstr]`), `_at` past the
	// introducer. The text it governs is the rest of this level, up to the next
	// truncation; a width of zero or less ends truncation and prints nothing.
	void truncation(bool print, char end, char introducer, int arg, tl::string& out) {
		char closer = introducer;
		if (introducer == '[') {
			int inner = 0;
			if (read_number(inner))
				arg = inner;
			if (_at >= _text.size())
				return;
			closer = ']';
			introducer = _text[_at++];
		}
		const std::size_t open = _at;
		std::size_t close = _text.find(closer, open);
		if (close == std::string_view::npos)
			close = _text.size();
		const std::string_view marker = _text.substr(open, close - open);
		_at = close < _text.size() ? close + 1 : close;
		if (arg <= 0)
			return;
		tl::string region;
		walk(print, end, true, region);
		if (print)
			put_truncated(region.view(), arg, marker, introducer == '<', out);
	}

	// --- Facts asked lazily ---------------------------------------------------

	[[nodiscard]] int euid() noexcept {
		if (_euid < 0)
			_euid = _facts.euid >= 0 ? _facts.euid : static_cast<int>(::geteuid());
		return _euid;
	}

	[[nodiscard]] std::string_view user() noexcept {
		if (_facts.user.data() != nullptr)
			return _facts.user;
		// zsh's USERNAME is the real user's name, looked up once.
		static char name[256];
		static bool looked = false;
		if (!looked) {
			looked = true;
			if (const passwd* pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_name != nullptr)
				std::strncpy(name, pw->pw_name, sizeof name - 1);
		}
		return name;
	}

	// %N and %x: `%1x` is the last component, as `%1/` is the directory's.
	static void put_file(std::string_view name, int components, tl::string& out) {
		if (components == 0) {
			out.append(name);
			return;
		}
		prompt_facts of;
		of.pwd = name;
		put_path(of, components, false, out);
	}

	// %m (`components` > 0 leading, < 0 trailing, of the dotted name) and %M.
	void put_host(int components, tl::string& out) {
		char buf[256];
		std::string_view host = _facts.host;
		if (host.data() == nullptr) {
			if (::gethostname(buf, sizeof buf) != 0)
				buf[0] = '\0';
			buf[sizeof buf - 1] = '\0';
			host = buf;
		}
		if (components == 0) {
			out.append(host);
			return;
		}
		if (components > 0) {
			std::size_t at = 0;
			for (; at < host.size(); ++at)
				if (host[at] == '.' && --components == 0)
					break;
			out.append(host.substr(0, at));
			return;
		}
		std::size_t at = host.size();
		while (at > 0) {
			--at;
			if (host[at] == '.' && ++components == 0) {
				++at;
				break;
			}
		}
		out.append(host.substr(at));
	}

	// %l (`/dev/tty` stripped, else `/dev/`) and %y (`/dev/` stripped); `()`
	// with no terminal.
	void put_tty(bool short_form, tl::string& out) {
		std::string_view name = _facts.tty;
		if (name.data() == nullptr) {
			const char* got = ::ttyname(0);
			name = got != nullptr ? std::string_view{got} : std::string_view{""};
		}
		if (name.empty()) {
			out.append("()");
			return;
		}
		if (short_form && name.substr(0, 8) == "/dev/tty")
			name.remove_prefix(8);
		else if (name.substr(0, 5) == "/dev/")
			name.remove_prefix(5);
		out.append(name);
	}

	[[nodiscard]] std::string_view psvar(int index) const noexcept {
		const std::int64_t count = _facts.psvar_count;
		std::int64_t at = index > 0 ? index - 1 : index < 0 ? count + index : -1;
		if (at < 0 || at >= count || _facts.psvar_element == nullptr)
			return {};
		return _facts.psvar_element(_facts.psvar_ctx, static_cast<std::uint32_t>(at));
	}

	[[nodiscard]] const std::tm& clock() noexcept {
		if (_facts.time != nullptr)
			return *_facts.time;
		if (!_have_clock) {
			_have_clock = true;
			timespec now{};
			::clock_gettime(CLOCK_REALTIME, &now);
			const std::time_t seconds = now.tv_sec;
			::localtime_r(&seconds, &_tm);
			_nanoseconds = now.tv_nsec;
		}
		return _tm;
	}

	void put_clock(std::string_view format, tl::string& out) {
		const std::tm& tm = clock();
		put_time(format, tm, _facts.time != nullptr ? _facts.nanoseconds : _nanoseconds, out);
	}

	std::string_view _text;
	const prompt_facts& _facts;
	prompt_flags _flags;
	std::size_t _at = 0;
	prompt_attributes _on;
	int _euid = -1;
	bool _have_clock = false;
	std::tm _tm{};
	long _nanoseconds = 0;
};

[[nodiscard]] std::int64_t number_of(const shell_state& state, std::string_view name) {
	std::string_view value;
	if (!state.lookup(name, value))
		return 0;
	const numeric_result parsed = parse_integer(value, numeric_site::prompt_variable);
	return parsed.status == numeric_parse::ok ? parsed.value : 0;
}

std::string_view psvar_at(const void* ctx, std::uint32_t index) {
	return (*static_cast<const array_view*>(ctx))[index];
}

constexpr int kPromptSubst = zsh_opt::row("promptsubst");
constexpr int kPromptPercent = zsh_opt::row("promptpercent");
constexpr int kPromptBang = zsh_opt::row("promptbang");
static_assert(kPromptSubst >= 0 && kPromptPercent >= 0 && kPromptBang >= 0);

// bash's prompt escapes (#469), of a PS1 and of `${x@P}`. Decoded first; what
// is left is expanded as if in double quotes when promptvars is on, so bytes
// a directory's name brings are escaped against that. `\!` and `\#` are both
// the history's number: lesh counts no commands apart from it.
void decode_bash_prompt(const shell_state& state, std::string_view text, bool expands,
                        tl::string& out) {
	const auto literal = [&](std::string_view value) {
		for (const char c : value) {
			if (expands && (c == '$' || c == '`' || c == '\\' || c == '"'))
				out.push_back('\\');
			out.push_back(c);
		}
	};
	const auto time = [&](std::string_view format) {
		timespec now{};
		::clock_gettime(CLOCK_REALTIME, &now);
		const std::time_t seconds = now.tv_sec;
		std::tm tm{};
		::localtime_r(&seconds, &tm);
		put_time(format, tm, now.tv_nsec, out);
	};
	const auto directory = [&](bool last_only) {
		std::string_view pwd;
		std::string_view home;
		if (pwd = state.working_directory(); pwd.empty())
			return;
		(void)state.lookup("HOME", home);
		const bool under = home.size() > 1 && under_directory(pwd, home);
		if (last_only) {
			if (under && pwd.size() == home.size())
				out.push_back('~');
			else
				literal(pwd.size() > 1 ? pwd.substr(pwd.rfind('/') + 1) : pwd);
			return;
		}
		if (under) {
			out.push_back('~');
			pwd.remove_prefix(home.size());
		}
		// PROMPT_DIRTRIM: that many components kept, after `...`.
		std::int64_t keep = number_of(state, "PROMPT_DIRTRIM");
		if (keep > 0) {
			std::size_t at = pwd.size();
			while (at > 0 && keep > 0)
				if (pwd[--at] == '/')
					--keep;
			if (at > 0) {
				out.append(under ? "/..." : "...");
				pwd.remove_prefix(at);
			}
		}
		literal(pwd);
	};
	const auto number = [&](std::uint64_t n) {
		char digits[24];
		std::snprintf(digits, sizeof digits, "%llu", static_cast<unsigned long long>(n));
		out.append(digits);
	};
	for (std::size_t i = 0; i < text.size(); ++i) {
		if (text[i] != '\\' || i + 1 >= text.size()) {
			out.push_back(text[i]);
			continue;
		}
		const char c = text[++i];
		switch (c) {
			case 'a': out.push_back('\a'); break;
			case 'e': out.push_back('\x1b'); break;
			case 'n': out.push_back('\n'); break;
			case 'r': out.push_back('\r'); break;
			case '\\': out.push_back('\\'); break;
			case '[':
			case ']': break;  // the editor finds the escape sequences itself
			case '$':
				if (::geteuid() == 0) {
					out.push_back('#');
					break;
				}
				if (expands)
					out.push_back('\\');
				out.push_back('$');
				break;
			case 'u':
				if (const passwd* const user = ::getpwuid(::getuid());
				    user != nullptr && user->pw_name != nullptr)
					literal(user->pw_name);
				break;
			case 'h':
			case 'H': {
				char host[256] = "";
				(void)::gethostname(host, sizeof host - 1);
				const std::string_view name{host};
				literal(c == 'h' ? name.substr(0, name.find('.')) : name);
				break;
			}
			case 'l': {
				const char* const tty = ::ttyname(0);
				const std::string_view name = tty != nullptr ? tty : "tty";
				out.append(name.substr(name.rfind('/') + 1));
				break;
			}
			case 's': out.append("bash"); break;  // the shell the preset is
			case 'v': out.append("5.3"); break;
			case 'V': out.append("5.3.0"); break;
			case 'w':
			case 'W': directory(c == 'W'); break;
			case 'j': number(state.live_jobs()); break;
			case '!':
			case '#': number(state.history_event()); break;
			case 'd': time("%a %b %d"); break;
			case 't': time("%H:%M:%S"); break;
			case 'T': time("%I:%M:%S"); break;
			case '@': time("%I:%M %p"); break;
			case 'A': time("%H:%M"); break;
			case 'D': {
				const std::size_t end = text.find('}', i);
				if (i + 1 >= text.size() || text[i + 1] != '{') {
					out.append("\\D");
					break;
				}
				const std::string_view format =
					text.substr(i + 2, end == std::string_view::npos ? end : end - i - 2);
				time(format.empty() ? "%H:%M:%S" : format);
				i = end == std::string_view::npos ? text.size() : end;
				break;
			}
			default: {
				if (const digit_run octal = scan_digits(text.substr(i, 3), 8, 0777); octal.consumed == 3) {
					if (const char byte = static_cast<char>(octal.value & 0xFF); byte != '\0')
						out.push_back(byte);
					i += 2;
					break;
				}
				out.push_back('\\');
				out.push_back(c);
			}
		}
	}
}

} // namespace

void render_prompt(std::string_view text, const prompt_facts& facts, prompt_flags flags,
                   tl::string& out, prompt_attributes* carried) {
	renderer r{text, facts, flags};
	const bool had = carried != nullptr && carried->any();
	if (had)
		r.attributes() = *carried;
	r.run(out);
	if (carried != nullptr && (had || r.attributes().any()))
		*carried = r.attributes();
}

void expand_prompt(const shell_state& state, std::string_view text, prompt_expansion how,
                   tl::string& out, prompt_attributes* carried) {
	prompt_flags flags;
	tl::string substituted;
	if (how == prompt_expansion::full && state.current_emulation().shell == emulation::bash) {
		const bool expands = state.zsh_option_on(static_cast<std::size_t>(kPromptSubst));
		tl::string decoded;
		decode_bash_prompt(state, text, expands, decoded);
		if (expands && decoded.view().find_first_of("$`\\") != std::string_view::npos &&
		    state.substitute_prompt(decoded.view(), substituted))
			out.append(substituted.view());
		else
			out.append(decoded.view());
		return;
	}
	if (how == prompt_expansion::full) {
		flags.percent = state.zsh_option_on(static_cast<std::size_t>(kPromptPercent));
		flags.bang = state.zsh_option_on(static_cast<std::size_t>(kPromptBang));
		// PROMPT_SUBST FIRST, on the whole string, as zsh does: a `%` a
		// substitution produced is an escape like any other.
		if (state.zsh_option_on(static_cast<std::size_t>(kPromptSubst))
		    && text.find_first_of("$`") != std::string_view::npos
		    && state.substitute_prompt(text, substituted))
			text = substituted.view();
	}
	if (!flags.percent && !flags.bang) {
		out.append(text);
		return;
	}

	prompt_facts facts;
	std::string_view value;
	facts.pwd = state.working_directory();
	const std::string_view home = state.lookup("HOME", value) ? value : std::string_view{};
	// zsh_directory_name runs for a text that shows the directory, not for each
	// line of a trace.
	const directory_base base =
		state.names_directories() && text.find_first_of("~cC.") == std::string_view::npos
			? directory_base{home, {}}
			: state.directory_base_of(facts.pwd, home);
	facts.home = base.path;
	facts.home_name = base.name;
	// Only for a text that can say %n: the first answer costs 0.3 ms (#354).
	if (text.find('n') != std::string_view::npos && state.lookup("USERNAME", value))
		facts.user = value;
	// zsh's `scriptname` and its `lineno`: a function's name with its lines
	// counted from the definition, `(eval)`, a dot script's path, the shell's
	// name for `-c` text and $0 otherwise - the place a zsh diagnostic names
	// (shell_state::call_frame).
	const shell_state::call_frame& frame = state.naming_frame();
	facts.script = !frame.name.empty() ? frame.name : state.zsh_origin_file();
	// A function's file is the one it was defined in, whoever calls it.
	facts.file = frame.function != nullptr ? state.function_file(*frame.function) : state.origin_file();
	facts.status = state.last_status();
	facts.jobs = state.live_jobs();
	facts.shlvl = number_of(state, "SHLVL");
	const std::uint32_t line = state.where().line;
	facts.file_line = line;
	facts.lineno = state.like_zsh() ? state.lineno() : frame.relative(line);
	facts.seconds = number_of(state, "SECONDS");
	facts.history = state.current_emulation().shell == emulation::bash ? bash_history_number(state)
	                                                                   : state.history_event();
	// Only for a text that can say %(-20l..): without a terminal the answer
	// costs an open of /dev/tty (#486).
	if (text.find('(') != std::string_view::npos && text.find('-') != std::string_view::npos)
		facts.columns = number_of(state, "COLUMNS");
	if (facts.columns <= 0)
		facts.columns = 80;
	parameter_value psvar;
	if (state.lookup_value("psvar", psvar)) {
		if (psvar.is_array) {
			facts.psvar_count = psvar.elements.count;
			facts.psvar_element = &psvar_at;
			facts.psvar_ctx = &psvar.elements;
		} else {
			// A scalar psvar is its first element.
			facts.psvar_count = 1;
			facts.psvar_element = [](const void* ctx, std::uint32_t) {
				return *static_cast<const std::string_view*>(ctx);
			};
			facts.psvar_ctx = &psvar.scalar;
		}
	}
	render_prompt(text, facts, flags, out, carried);
}

} // namespace lesh::runtime
