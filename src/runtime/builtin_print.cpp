// `print` (#294), zsh's, built in.
//
// Every zsh test corpus - zsh's own Test/*.ztst and zshrs's parity snippets -
// writes its output with `print`, so without it none of them can be imported.
// The scope is the part those corpora lean on: -r, -l, -n, -N, `--`, and the
// escapes zsh decodes without -r. THE REFERENCE IS `zsh -f`, measured against
// zsh 5.9 on macOS, and tests/spec_zsh/print.spec holds the cases.
//
// THE OPTIONS ARE ZSH'S GRAMMAR, NOT POSIX'S, so this does not use `lesh::args`,
// for `echo`'s reason: the table cannot say what zsh says.
//
//   - A lone `-` ENDS the options and is consumed, as `--` is: `print - -n`
//     prints `-n`. POSIX makes a lone `-` an operand.
//   - A word whose second character is a DIGIT is an operand: `print -1n a`
//     prints `-1n a`. A digit later in a cluster is a bad option (`-n1`).
//   - A `-` inside a cluster is skipped: `print -n- a` is `print -n a`.
//   - A word starting with `+` is an operand: `print +n` prints `+n`.
//
// -u N writes to descriptor N (#368), which add-zsh-hook's usage needs.
//
// -P is zsh's prompt expansion (#370), runtime/prompt_escapes.h's, run on each
// argument after its escapes are decoded.
//
// THE REST OF ZSH'S LETTERS ARE REFUSED, NOT HALF-DONE. -z, -s, -f, -a,
// -c, -C, -o, -O, -i, -m, -R, -b, -D, -v, -x, -X, -S and -p are real options in
// zsh: each says it is not supported here, status 2, and nothing is printed. A
// letter zsh does not know either is `Illegal option`, status 2 as every lesh
// builtin's is, where zsh says `bad option` with status 1.
//
// ESCAPES WITHOUT -r, beyond the set runtime/escape.h shares with printf:
//
//   - An UNKNOWN escape drops its backslash: `\q` is `q`. A trailing backslash
//     is a backslash.
//   - `\NNN` is one to three octal digits, the leading `0` counted among them:
//     `\0101` is `\010` then `1`. printf's %b reads `\0` as a prefix; print
//     does not.
//   - `\xH` and `\xHH` - and `\x` with no digit is a NUL.
//   - `\uNNNN` and `\UNNNNNNNN`, encoded as UTF-8 whatever the locale, with no
//     digit a NUL. zsh encodes past U+10FFFF and encodes surrogates too, in the
//     original six-byte UTF-8, and so does this.
//   - `\c` ends ALL output: the rest of this argument, every argument after it,
//     and the final newline. The separator before it has already been written.
//   - `\M` and `\C` (each optionally followed by `-`) modify the next byte: meta
//     sets its high bit, control masks it to 0x9f - `\C-?` is DEL. `\u` and `\U`
//     clear a pending modifier; an argument that ends first drops it.

#include "runtime/builtins.h"

#include "runtime/diagnostic.h"
#include "runtime/escape.h"
#include "runtime/output_sink.h"
#include "runtime/prompt_escapes.h"
#include "substrate/numeric.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <unistd.h>

namespace lesh::runtime {

namespace {

constexpr int kUsage = 2;

// zsh's options this builtin knows and refuses.
constexpr std::string_view kNotSupported = "zsfacCoOimRbDvxXS";

struct print_opts {
	bool raw = false;          // -r: no escapes
	bool lines = false;        // -l: one argument per line
	bool no_newline = false;   // -n: no terminator
	bool nul = false;          // -N: NUL-separated and NUL-terminated
	bool prompt = false;       // -P: prompt expansion (#370)
	int fd = 1;                // -u N: to descriptor N (#368)
};

int hex_digit(char c) noexcept {
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

// Up to `most` hex digits from `text`, advanced past them. None is zero.
uint32_t read_hex(const char*& text, int most) noexcept {
	uint32_t value = 0;
	for (int d = 0; d < most; ++d) {
		const int digit = hex_digit(*text);
		if (digit < 0)
			break;
		value = (value << 4) | static_cast<uint32_t>(digit);
		++text;
	}
	return value;
}

// zsh's `ucs4tomb`: UTF-8 as RFC 2279 wrote it, up to six bytes and 31 bits,
// so every value `\U` can spell has an encoding.
void put_utf8(output_sink& sink, uint32_t code) {
	char out[6];
	int length = 1;
	if (code < 0x80) {
		out[0] = static_cast<char>(code);
	} else {
		static constexpr uint32_t kLimit[] = {0x800, 0x10000, 0x200000, 0x4000000};
		static constexpr unsigned char kLead[] = {0xc0, 0xe0, 0xf0, 0xf8, 0xfc};
		length = 2;
		while (length - 2 < 4 && code >= kLimit[length - 2])
			++length;
		for (int i = length - 1; i > 0; --i) {
			out[i] = static_cast<char>(0x80 | (code & 0x3f));
			code >>= 6;
		}
		out[0] = static_cast<char>(kLead[length - 2] | code);
	}
	sink.put(std::string_view{out, static_cast<size_t>(length)});
}

// One argument, escapes decoded, straight to standard output - no buffer, so a
// warm `print` costs what a warm `echo` does. False when it met `\c`.
//
// `echo` reads zsh's GETKEYS_ECHO set (#341), which differs from print's in
// three ways: an unknown escape KEEPS its backslash (`\q` is `\q`), octal is
// `\0` and up to three more digits (`\0101` is `A`, `\101` is itself), and
// `\M`, `\C` and `\E` are unknown.
bool put_decoded(output_sink& sink, const char* text, bool echo = false) {
	// zsh's getkeystring: `meta` is 2 when `\C` came first, so the high bit is
	// set BEFORE the control mask and `\C-\M-?` is 0x9f where `\M-\C-?` is 0xff.
	int meta = 0;
	bool control = false;
	const auto put = [&](int value) {
		auto byte = static_cast<unsigned char>(value);
		if (meta == 2)
			byte |= 0x80;
		if (control)
			byte = byte == '?' ? 0x7f : static_cast<unsigned char>(byte & 0x9f);
		if (meta == 1)
			byte |= 0x80;
		meta = 0;
		control = false;
		sink.put(static_cast<char>(byte));
	};
	for (;;) {
		if (meta == 0 && !control) {
			const size_t run = std::strcspn(text, "\\");
			sink.put(std::string_view{text, run});
			text += run;
		}
		const char ch = *text;
		if (ch == '\0')
			return true;
		++text;
		if (ch != '\\') {
			put(ch);
			continue;
		}
		if (echo) {
			const char e = *text;
			if (e == 'M' || e == 'C' || e == 'E' || (e >= '1' && e <= '7')) {
				put('\\');   // unknown to echo: the byte after prints as text
				continue;
			}
			if (e == '0') {
				int value = 0;
				++text;
				for (int digits = 0; digits < 3 && escape::is_octal(*text); ++digits)
					value = (value << 3) | (*text++ - '0');
				put(value);
				continue;
			}
		}
		switch (*text) {
			case 'c':
				return false;
			case 'M':
				if (*++text == '-')
					++text;
				meta = control ? 2 : 1;
				continue;
			case 'C':
				if (*++text == '-')
					++text;
				control = true;
				continue;
			case 'x':
				++text;
				put(static_cast<int>(read_hex(text, 2)));
				continue;
			case 'u':
			case 'U': {
				const int most = *text == 'u' ? 4 : 8;
				++text;
				meta = 0;
				control = false;
				put_utf8(sink, read_hex(text, most));
				continue;
			}
			default: {
				int value = 0;
				const char* after = escape::read(text, value);
				// Unknown: zsh's print drops the backslash and prints the
				// character, echo keeps both. A trailing backslash has no
				// character, and prints itself.
				if (after == text && *text != '\0' && !echo)
					value = static_cast<unsigned char>(*after++);
				text = after;
				put(value);
				continue;
			}
		}
	}
}

} // namespace

// zsh's `echo` (#341), when bsdecho is off. Its options are `-n`, `-e` and
// `-E`, clustered, in words made only of those letters: any other word ends
// them and is printed, `-x` and `--` included. A lone `-` ends them and is
// consumed. Escapes are read unless -E came without -e: zsh tests -e first.
builtin_result zsh_echo(shell_state& state, char** argv, bool bsd) {
	char** operand = argv + 1;
	bool newline = true, e = false, big_e = false;
	for (; *operand != nullptr; ++operand) {
		const char* word = *operand;
		if (word[0] != '-')
			break;
		if (word[1] == '\0') {
			++operand;
			break;
		}
		if (word[std::strspn(word + 1, "neE") + 1] != '\0')
			break;
		for (const char* letter = word + 1; *letter != '\0'; ++letter) {
			newline = newline && *letter != 'n';
			e = e || *letter == 'e';
			big_e = big_e || *letter == 'E';
		}
	}
	const bool decode = e || (!big_e && !bsd);
	output_sink out{state.captured_output()};
	for (char** a = operand; *a != nullptr; ++a) {
		if (a != operand)
			out.put(' ');
		if (!decode)
			out.put(*a);
		else if (!put_decoded(out, *a, /*echo=*/true))
			return {0};   // `\c`: nothing more, not even the newline
	}
	if (newline)
		out.put('\n');
	return {0};
}

builtin_result builtin_print(shell_state& state, char** argv) {
	print_opts o;
	char** operand = argv + 1;
	for (; *operand != nullptr; ++operand) {
		const char* word = *operand;
		if (word[0] != '-')
			break;
		if (word[1] == '\0' || (word[1] == '-' && word[2] == '\0')) {
			++operand;   // `-` and `--` end the options and are consumed
			break;
		}
		if (word[1] >= '0' && word[1] <= '9')
			break;
		for (const char* letter = word + 1; *letter != '\0'; ++letter) {
			switch (*letter) {
				case '-': break;
				case 'r': o.raw = true; break;
				case 'l': o.lines = true; break;
				case 'n': o.no_newline = true; break;
				case 'N': o.nul = true; break;
				case 'P': o.prompt = true; break;
				case 'p':
					// The coprocess's input (job_keywords.cpp).
					if (state.coprocess().write < 0) {
						report("print: -p: no coprocess");
						return {1};
					}
					o.fd = state.coprocess().write;
					break;
				case 'u': {
					// `-u N`, `-uN`: the descriptor, the rest of this word or the
					// next one, as zsh reads it.
					const char* digits = letter + 1;
					if (*digits == '\0' && operand[1] != nullptr)
						digits = *++operand;
					const std::string_view text{digits};
					const numeric_result fd = parse_integer(text, numeric_site::print_descriptor);
					if (fd.status != numeric_parse::ok) {
						report("print: number expected after -u: %s", digits);
						return {1};
					}
					o.fd = static_cast<int>(fd.value);
					letter = digits + text.size() - 1;
					break;
				}
				default:
					if (kNotSupported.find(*letter) != std::string_view::npos) {
						report("print: -%c: option not supported", *letter);
						return {kUsage};
					}
					return {report_option_error(
						"print", args::error{args::error_kind::unknown_option, *letter})};
			}
		}
	}

	// Another descriptor's text is built whole and written once.
	tl::string other;
	output_sink out{o.fd != 1 ? &other : state.captured_output()};
	const char separator = o.lines ? '\n' : o.nul ? '\0' : ' ';
	bool terminate = !o.no_newline;
	// -P EXPANDS WHAT THE ESCAPES LEFT, as zsh's does: `print -P '\x25n'` is
	// the user name. Into a string first, then through runtime/prompt_escapes.h.
	tl::string decoded;
	tl::string expanded;
	for (char** a = operand; *a != nullptr; ++a) {
		if (a != operand)
			out.put(separator);
		if (o.prompt) {
			decoded.clear();
			output_sink into{&decoded};
			bool more = true;
			if (o.raw)
				into.put(*a);
			else
				more = put_decoded(into, *a);
			expanded.clear();
			expand_prompt(state, decoded.view(), prompt_expansion::full, expanded);
			out.put(expanded.view());
			if (!more) {
				terminate = false;
				break;
			}
		} else if (o.raw) {
			out.put(*a);
		} else if (!put_decoded(out, *a)) {
			terminate = false;   // `\c`: nothing more, not even the terminator
			break;
		}
	}
	if (terminate)
		out.put(o.nul ? '\0' : '\n');
	if (o.fd != 1) {
		std::fflush(stdout);
		for (size_t at = 0; at < other.size();) {
			const ssize_t wrote = ::write(o.fd, other.data() + at, other.size() - at);
			if (wrote < 0 && errno == EINTR)
				continue;
			if (wrote <= 0) {
				report("print: write error: %s", std::strerror(errno));
				return {1};
			}
			at += static_cast<size_t>(wrote);
		}
	}
	return {0};
}

} // namespace lesh::runtime
