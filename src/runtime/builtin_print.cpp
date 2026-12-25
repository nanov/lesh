// `print` (#294), zsh's, built in.
//
// Every zsh test corpus - zsh's own Test/*.ztst and zshrs's parity snippets -
// writes its output with `print`, so without it none of them can be imported.
// THE REFERENCE IS `zsh -f`, measured against zsh 5.9 on macOS; tests/spec_zsh
// and tests/spec_zsh_native hold the cases, and zsh's B03print scores them.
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
//   - -C, -f, -u, -v, -x and -X take the rest of their word or the next one;
//     with neither, zsh's `argument expected: -f`, status 1.
//   - AFTER -R, BSD echo: only words made of `n` and `e` are options, and a
//     lone `-` ends them. `print -R -r a` prints `-r a`. -e decodes escapes.
//
// THE OPTIONS, in the order zsh applies them:
//
//   -m PAT    the first argument is a pattern; arguments it does not match go.
//   -o -O -i  sort the arguments, ascending or descending, -i ignoring case. In
//             byte order, which is zsh's under LC_ALL=C - `${(o)x}`'s reading.
//   (escapes) decoded unless -r, or -R without -e, or -f.
//   -P        zsh's prompt expansion (#370), runtime/prompt_escapes.h's.
//   -D        $HOME at the front of an argument becomes `~`.
//   -f FMT    printf's engine (runtime/print_engine.h) over the arguments, zsh's
//             reading whatever the emulation, since print is zsh's builtin. -l,
//             -n, -N, -c and -x do nothing beside it. With -m or -o and no
//             argument left, nothing is printed at all.
//   -c -C N   in columns: -c as many as $COLUMNS holds, -C N exactly N, filled
//             down, or across with -a. A row ends in a newline, or -N's NUL; -n
//             does nothing here.
//   -l -N     one argument per line; NUL-separated and NUL-terminated.
//   -x N -X N tabs expanded to stops N apart: -X every tab, -x only a tab before
//             anything else on its line or in its argument.
//   -n        no terminator.
//   -v NAME   the output assigned to NAME, without its terminator. With -f, an
//             indexed array NAME takes one element per pass of the format.
//   -u N, -p  to descriptor N (#368), or to the coprocess.
//
// REFUSED, NOT HALF-DONE: -s and -S (the history), -z (the editor's buffer
// stack) and -b (bindkey's escapes) are real options in zsh, and each says it
// is not supported here, status 2, with nothing printed. A letter zsh does not
// know either is `Illegal option`, status 2 as every lesh builtin's is, where
// zsh says `bad option` with status 1.
//
// THE FAST PATH: none of -m -o -O -D -c -C -x -X -f -v. Each argument goes
// straight to the sink, decoded as it goes - no buffer, so a warm `print` costs
// what a warm `echo` does. Anything else builds the arguments first.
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

#include "runtime/nul_values.h"
#include "runtime/builtins.h"

#include "runtime/diagnostic.h"
#include "runtime/escape.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/print_engine.h"
#include "runtime/prompt_escapes.h"
#include "substrate/collate.h"
#include "substrate/grapheme.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <sys/ioctl.h>
#include <unistd.h>

namespace lesh::runtime {

namespace {

constexpr int kUsage = 2;

// zsh's options this builtin knows and refuses.
constexpr std::string_view kNotSupported = "b";

struct print_opts {
	bool raw = false;          // -r: no escapes
	bool lines = false;        // -l: one argument per line
	bool no_newline = false;   // -n: no terminator
	bool nul = false;          // -N: NUL-separated and NUL-terminated
	bool prompt = false;       // -P: prompt expansion (#370)
	bool bsd = false;          // -R: BSD echo
	bool bsd_escapes = false;  // -e after -R
	bool sort = false;         // -o, -O
	bool descending = false;   // -O
	bool fold = false;         // -i
	bool match = false;        // -m
	bool directories = false;  // -D
	bool columns = false;      // -c
	bool across = false;       // -a
	const char* column_count = nullptr;   // -C N
	const char* tab_stop = nullptr;       // -x N, -X N
	bool all_tabs = false;                // -X
	const char* format = nullptr;         // -f FMT
	const char* var = nullptr;            // -v NAME
	bool to_history = false;              // -s, -S
	bool to_prompt = false;               // -z
	int fd = 1;                           // -u N (#368), -p

	// Whatever needs the arguments built before anything is written.
	[[nodiscard]] bool slow() const noexcept {
		return sort || match || directories || columns || column_count != nullptr ||
		       tab_stop != nullptr || format != nullptr || var != nullptr;
	}
	[[nodiscard]] bool decodes() const noexcept { return !raw && (!bsd || bsd_escapes); }
};

// A diagnostic as zsh words a builtin's under zshdiagnostics, `(eval):print:1:
// message`, and positioned as every lesh diagnostic is otherwise.
__attribute__((format(printf, 2, 3)))
void complain(const shell_state& state, const char* fmt, ...) {
	std::fflush(stdout);
	std::va_list args;
	va_start(args, fmt);
	if (state.opts().on(zsh_opt::opt::zshdiagnostics)) {
		write_zsh_prefix(stderr, "print");
		std::vfprintf(stderr, fmt, args);
	} else {
		write_diagnostic_prefix(stderr);
		std::fputs("print: ", stderr);
		std::vfprintf(stderr, fmt, args);
		write_alias_chain(stderr);
	}
	va_end(args);
	std::fputc('\n', stderr);
}

// The value of an option that takes one: the rest of this word, or the next
// word. `letter` is left on the word's last byte, so the cluster ends there.
// Null when there is neither.
const char* option_value(const char*& letter, char**& operand) noexcept {
	const char* value = letter + 1;
	if (*value == '\0') {
		if (operand[1] == nullptr)
			return nullptr;
		value = *++operand;
	}
	letter = value + std::strlen(value) - 1;
	return value;
}

// A count zsh reads with zstrtol: the whole word, or `complaint`, status 1.
bool read_count(const shell_state& state, const char* text, int& count,
                const char* complaint) {
	const numeric_result n = parse_integer(std::string_view{text}, numeric_site::print_count);
	if (n.status == numeric_parse::not_a_number) {
		complain(state, complaint, text);
		return false;
	}
	count = static_cast<int>(n.value);
	return true;
}

// Characters, for a column's width: UTF-8 continuation bytes take none.
size_t width_of(std::string_view text) noexcept {
	size_t width = 0;
	for (const char c : text)
		width += (static_cast<unsigned char>(c) & 0xc0) != 0x80 ? 1 : 0;
	return width;
}

void pad(output_sink& out, size_t from, size_t to) {
	for (; from < to; ++from)
		out.put(' ');
}

// -x and -X, over one piece of output. `column` carries across pieces; a piece
// that is an argument starts `leading`, as does every line.
struct tab_expander {
	int stop;
	bool all;
	size_t column = 0;

	void put(output_sink& out, std::string_view text, bool argument) {
		bool leading = argument;
		for (size_t i = 0; i < text.size(); ++i) {
			const char c = text[i];
			if (c == '\t') {
				const size_t to = (column / static_cast<size_t>(stop) + 1) * static_cast<size_t>(stop);
				if (all || leading)
					pad(out, column, to);
				else
					out.put('\t');
				column = to;
				continue;
			}
			out.put(c);
			if (c == '\n') {
				column = 0;
				leading = true;
				continue;
			}
			leading = false;
			const auto byte = static_cast<unsigned char>(c);
			if (byte >= 0xc0) [[unlikely]] {
				// A character's columns: two for a wide one (`ＺＳＨ`).
				const grapheme::decoded d = grapheme::decode(text, i);
				column += d.valid ? static_cast<size_t>(grapheme::default_width_policy.resolve(
				                        grapheme::codepoint_width_class(d.cp)))
				                  : 1;
			} else if (c != '\0' && (byte & 0xc0) != 0x80) {
				++column;
			}
		}
	}
};

int compare_bytes(std::string_view a, std::string_view b, bool fold) noexcept {
	if (!fold)
		return a.compare(b);
	const size_t n = std::min(a.size(), b.size());
	for (size_t i = 0; i < n; ++i) {
		auto x = static_cast<unsigned char>(a[i]);
		auto y = static_cast<unsigned char>(b[i]);
		if (x >= 'A' && x <= 'Z')
			x = static_cast<unsigned char>(x + 32);
		if (y >= 'A' && y <= 'Z')
			y = static_cast<unsigned char>(y + 32);
		if (x != y)
			return x < y ? -1 : 1;
	}
	return a.size() < b.size() ? -1 : a.size() > b.size() ? 1 : 0;
}

} // namespace

// One argument, escapes decoded, straight to the sink. False when it met `\c`.
//
// `echo` reads zsh's GETKEYS_ECHO set (#341), which differs from print's in
// three ways: an unknown escape KEEPS its backslash (`\q` is `\q`), octal is
// `\0` and up to three more digits (`\0101` is `A`, `\101` is itself), and
// `\M`, `\C` and `\E` are unknown. printf's zsh `%b` reads echo's set, but `\E`
// is ESC there, lesh's reading since #299, and in bash's echo, where `\x` and
// `\u` without a digit are unknown.
bool put_decoded(output_sink& sink, const char* text, escape_set set) {
	const bool echo = set != escape_set::print;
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
			if (e == 'M' || e == 'C' || (e == 'E' && set == escape_set::echo) ||
			    (e >= '1' && e <= '7') ||
			    (set == escape_set::bash_echo && (e == 'x' || e == 'u' || e == 'U') &&
			     escape::hex_digit(text[1]) < 0)) {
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
				put(static_cast<int>(escape::read_hex(text, 2)));
				continue;
			case 'u':
			case 'U': {
				const int most = *text == 'u' ? 4 : 8;
				++text;
				meta = 0;
				control = false;
				char bytes[6];
				const int length = escape::encode_utf8(escape::read_hex(text, most), bytes);
				sink.put(std::string_view{bytes, static_cast<size_t>(length)});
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

bool put_decoded_word(const shell_state& state, output_sink& sink, const char* word,
                      escape_set set) {
	if (!state.has_nul_words()) [[likely]]
		return put_decoded(sink, word, set);
	const std::string_view text = state.argument(word);
	// Each piece ends in a NUL, the word's own or one in the value (#471).
	for (;;) {
		if (!put_decoded(sink, word, set))
			return false;
		word += std::strlen(word);
		if (word == text.data() + text.size()) [[likely]]
			return true;
		sink.put('\0');
		++word;
	}
}

namespace {

// -c and -C: the words in `columns` columns of the widest word's width plus
// two, filled down - or across with -a - as zsh's bin_print lays them out. A
// cell is padded when another follows it in its row, and across, whenever it is
// not in the last column.
void put_columns(output_sink& out, const tl::vector<std::string_view>& words, size_t columns,
                 size_t cell, bool across, char end_of_row) {
	const size_t count = words.size();
	const size_t rows = (count + columns - 1) / columns;
	for (size_t row = 0; row < rows; ++row) {
		if (across) {
			for (size_t column = 0; column < columns; ++column) {
				const size_t i = row * columns + column;
				if (i >= count)
					break;
				out.put(words[i]);
				if (column + 1 < columns)
					pad(out, width_of(words[i]), cell);
			}
		} else {
			for (size_t i = row; i < count; i += rows) {
				out.put(words[i]);
				if (i + rows < count)
					pad(out, width_of(words[i]), cell);
			}
		}
		out.put(end_of_row);
	}
}

// The width -c fills: $COLUMNS, or the terminal's when it is unset, or 0 - one
// column - off a terminal, which is what zsh's $COLUMNS is there.
size_t terminal_columns(const shell_state& state) {
	std::string_view value;
	if (state.lookup("COLUMNS", value)) {
		const numeric_result n = parse_integer(value, numeric_site::line_length);
		return n.status == numeric_parse::not_a_number ? 0 : static_cast<size_t>(n.value);
	}
	winsize size{};
	if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0)
		return size.ws_col;
	return 0;
}

// EVERYTHING BUT THE FAST PATH: the arguments built first - matched, decoded,
// expanded, abbreviated, sorted - then printed by format, in columns, or joined.
// `measured` and `pass_ends` are -f's, for an array -v.
int print_slow(shell_state& state, const print_opts& o, char** args, output_sink& out,
               const tl::string* measured, tl::vector<size_t>* pass_ends) {
	const char* pattern = nullptr;
	if (o.match) {
		if (*args == nullptr) {
			complain(state, "no pattern specified");
			return 1;
		}
		pattern = *args++;
	}

	// One buffer, each argument followed by a NUL so -f can hand them on as C
	// strings; the views are taken once it has stopped growing.
	tl::string text;
	tl::vector<size_t> starts;
	bool truncated = false;
	{
		tl::string decoded;
		tl::string expanded;
		prompt_attributes attributes = o.prompt ? state.shown_attributes() : prompt_attributes{};
		const std::string_view home = o.directories ? state.home_directory() : std::string_view{};
		for (char** a = args; *a != nullptr && !truncated; ++a) {
			if (pattern != nullptr && !state.name_matches(pattern, state.argument(*a)))
				continue;
			std::string_view word = state.argument(*a);
			if (o.format == nullptr && o.decodes()) {
				decoded.clear();
				output_sink into{&decoded};
				truncated = !put_decoded_word(state, into, *a, escape_set::print);
				word = decoded.view();
			}
			if (o.prompt) {
				expanded.clear();
				expand_prompt(state, word, prompt_expansion::full, expanded, &attributes);
				state.leave_attributes(attributes);
				word = expanded.view();
			}
			starts.push_back(text.size());
			if (o.directories) {
				const directory_base base = state.directory_base_of(word, home);
				if (under_directory(word, base.path)) {
					text.push_back('~');
					text.append(base.name);
					word.remove_prefix(base.path.size());
				}
			}
			text.append(word);
			text.push_back('\0');
		}
	}
	tl::vector<std::string_view> words;
	for (size_t i = 0; i < starts.size(); ++i) {
		const size_t end = i + 1 < starts.size() ? starts[i + 1] : text.size();
		words.push_back(std::string_view{text.data() + starts[i], end - starts[i] - 1});
	}

	if (o.sort && words.size() > 1) {
		tl::vector<size_t> order;
		for (size_t i = 0; i < words.size(); ++i)
			order.push_back(i);
		// The locale's order, as for `${(o)...}`. Each word ends in a NUL in
		// `text`; folded, in a copy of it.
		const ::locale_t locale = collate::named(collate::sorting_name(
			[&](std::string_view name, std::string_view& value) { return state.lookup(name, value); }));
		tl::string folded;
		if (locale != nullptr && o.fold) {
			for (const char c : text)
				folded.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
		}
		const char* const keys = folded.empty() ? text.data() : folded.data();
		std::sort(order.begin(), order.end(), [&](size_t x, size_t y) {
			const int c = locale != nullptr ? collate_values({keys + starts[x], words[x].size()},
			                                                 {keys + starts[y], words[y].size()}, locale)
			                                : compare_bytes(words[x], words[y], o.fold);
			if (c == 0)
				return x < y;
			return o.descending ? c > 0 : c < 0;
		});
		tl::vector<std::string_view> sorted;
		for (const size_t i : order)
			sorted.push_back(words[i]);
		words = sorted;
	}

	if (o.format != nullptr) {
		if ((o.match || o.sort) && words.empty())
			return 0;
		tl::vector<char*> pointers;
		for (const std::string_view w : words)
			pointers.push_back(const_cast<char*>(w.data()));
		pointers.push_back(nullptr);
		return run_printf(state, "print", true, o.format, pointers.data(), out, measured, pass_ends)
		    .status;
	}

	if (o.columns || o.column_count != nullptr) {
		int requested = 0;
		if (o.column_count != nullptr) {
			if (!read_count(state, o.column_count, requested, "number expected after -C: %s"))
				return 1;
			if (requested <= 0) {
				complain(state, "invalid number of columns: %s", o.column_count);
				return 1;
			}
		}
		const char end_of_row = o.nul ? '\0' : '\n';
		if (words.empty())
			return 0;   // no rows at all, so not even a newline
		size_t widest = 0;
		for (const std::string_view w : words)
			widest = std::max(widest, width_of(w));
		const size_t cell = widest + 2;
		size_t columns = static_cast<size_t>(requested);
		if (o.column_count == nullptr) {
			columns = (terminal_columns(state) + 1) / cell;
			if (columns == 0)
				columns = 1;
		}
		put_columns(out, words, columns, cell, o.across, end_of_row);
		return 0;
	}

	int stop = 0;
	if (o.tab_stop != nullptr) {
		if (!read_count(state, o.tab_stop, stop, "positive integer expected after -x: %s"))
			return 1;
		if (stop <= 0) {
			complain(state, "positive integer expected after -x: %s", o.tab_stop);
			return 1;
		}
	}
	const char separator = o.lines ? '\n' : o.nul ? '\0' : ' ';
	tab_expander tabs{stop, o.all_tabs};
	for (size_t i = 0; i < words.size(); ++i) {
		if (i != 0) {
			if (stop != 0)
				tabs.put(out, std::string_view{&separator, 1}, false);
			else
				out.put(separator);
		}
		if (stop != 0)
			tabs.put(out, words[i], true);
		else
			out.put(words[i]);
	}
	// -v leaves the terminator off, except -l's newline: zsh's `print -v x -l a`
	// assigns `a` and a newline.
	if (!truncated && !o.no_newline && (o.var == nullptr || o.lines))
		out.put(o.nul ? '\0' : '\n');
	return 0;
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
			// bash prints it.
			if (state.current_emulation().shell != emulation::bash)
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
			out.put(state.argument(*a));
		else if (!put_decoded_word(state, out, *a, state.current_emulation().shell == emulation::bash
		                                   ? escape_set::bash_echo
		                                   : escape_set::echo))
			return {0};   // `\c`: nothing more, not even the newline
	}
	if (newline)
		out.put('\n');
	return {0};
}

void shell_state::push_buffer(std::string_view text) {
	if (_editor_console != nullptr)
		_editor_console->push_line(text);
	else
		_set_aside.emplace_back(text);
}

bool shell_state::pop_buffer(tl::string& out) {
	if (_editor_console != nullptr)
		return _editor_console->pop_line(out);
	if (_set_aside.empty())
		return false;
	out = std::move(_set_aside.back());
	_set_aside.pop_back();
	return true;
}

builtin_result builtin_pushln(shell_state& state, char** argv) {
	char print[] = "print";
	char options[] = "-nz";
	char end[] = "--";
	tl::vector<char*> words;
	for (char* const word : {print, options, end})
		words.push_back(word);
	for (char** a = argv + (argv[1] != nullptr && std::strcmp(argv[1], "--") == 0 ? 2 : 1); *a != nullptr; ++a)
		words.push_back(*a);
	words.push_back(nullptr);
	return builtin_print(state, words.data());
}

builtin_result builtin_print(shell_state& state, char** argv) {
	print_opts o;
	char** operand = argv + 1;
	for (; *operand != nullptr; ++operand) {
		const char* word = *operand;
		if (word[0] != '-')
			break;
		if (o.bsd) {
			// BSD echo: a lone `-` ends the options, a word of `n` and `e` is
			// options, and any other word is the first argument.
			if (word[1] == '\0') {
				++operand;
				break;
			}
			if (word[std::strspn(word + 1, "ne") + 1] != '\0')
				break;
			for (const char* letter = word + 1; *letter != '\0'; ++letter) {
				o.no_newline = o.no_newline || *letter == 'n';
				o.bsd_escapes = o.bsd_escapes || *letter == 'e';
			}
			continue;
		}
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
				case 'R': o.bsd = true; break;
				case 'o': o.sort = true; break;
				case 'O':
					o.sort = true;
					o.descending = true;
					break;
				case 'i': o.fold = true; break;
				case 'm': o.match = true; break;
				case 's':
				case 'S': o.to_history = true; break;
				case 'z': o.to_prompt = true; break;
				case 'D': o.directories = true; break;
				case 'c': o.columns = true; break;
				case 'a': o.across = true; break;
				case 'p':
					// The coprocess's input (job_keywords.cpp).
					if (state.coprocess().write < 0) {
						report("print: -p: no coprocess");
						return {1};
					}
					o.fd = state.coprocess().write;
					break;
				case 'C':
				case 'f':
				case 'u':
				case 'v':
				case 'x':
				case 'X': {
					const char option = *letter;
					const char* value = option_value(letter, operand);
					if (value == nullptr) {
						complain(state, "argument expected: -%c", option);
						return {1};
					}
					if (option == 'C') {
						o.column_count = value;
					} else if (option == 'f') {
						o.format = value;
					} else if (option == 'v') {
						o.var = value;
					} else if (option == 'u') {
						// `-u N`, `-uN`: the descriptor, as zsh reads it.
						const numeric_result fd =
							parse_integer(std::string_view{value}, numeric_site::print_descriptor);
						if (fd.status != numeric_parse::ok) {
							report("print: number expected after -u: %s", value);
							return {1};
						}
						o.fd = static_cast<int>(fd.value);
					} else {
						o.tab_stop = value;
						o.all_tabs = option == 'X';
					}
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

	// Another descriptor's text, or a variable's, is built whole first.
	tl::string other;
	output_sink out{o.var != nullptr || o.fd != 1 || o.to_history || o.to_prompt ? &other : state.captured_output()};
	int status = 0;
	if (o.slow()) {
		tl::vector<size_t> pass_ends;
		status = print_slow(state, o, operand, out, &other,
		                    o.var != nullptr && o.format != nullptr ? &pass_ends : nullptr);
		if (o.var != nullptr) {
			if (status == 0 && state.like_zsh() && !state.is_array(o.var))
				return give_scalar(state, o.var, other.view());
			if (status == 0 &&
			    !assign_printed(state, "print", o.var, other, &pass_ends, true))
				return {1};
			return {status};
		}
	} else {
		const char separator = o.lines ? '\n' : o.nul ? '\0' : ' ';
		const bool decode = o.decodes();
		bool terminate = !o.no_newline;
		// -P EXPANDS WHAT THE ESCAPES LEFT, as zsh's does: `print -P '\x25n'` is
		// the user name. Into a string first, then through runtime/prompt_escapes.h.
		tl::string decoded;
		tl::string expanded;
		prompt_attributes attributes = o.prompt ? state.shown_attributes() : prompt_attributes{};
		for (char** a = operand; *a != nullptr; ++a) {
			if (a != operand)
				out.put(separator);
			if (o.prompt) {
				decoded.clear();
				output_sink into{&decoded};
				bool more = true;
				if (!decode)
					into.put(state.argument(*a));
				else
					more = put_decoded_word(state, into, *a, escape_set::print);
				expanded.clear();
				expand_prompt(state, decoded.view(), prompt_expansion::full, expanded, &attributes);
				state.leave_attributes(attributes);
				out.put(expanded.view());
				if (!more) {
					terminate = false;
					break;
				}
			} else if (!decode) {
				out.put(state.argument(*a));
			} else if (!put_decoded_word(state, out, *a, escape_set::print)) {
				terminate = false;   // `\c`: nothing more, not even the terminator
				break;
			}
		}
		if (terminate)
			out.put(o.nul ? '\0' : '\n');
	}
	if (o.to_prompt) {
		state.push_buffer(other.view().substr(0, other.size() - (other.view().ends_with('\n') ? 1 : 0)));
		return {status};
	}
	if (o.to_history) {
		// A subshell's history goes with it.
		if (history_console* const console = state.history(); console != nullptr && !state.in_subshell() &&
		                                                     state.layer_depth() == 0)
			console->append(other.view().substr(0, other.size() - (other.view().ends_with('\n') ? 1 : 0)));
		return {status};
	}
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
	return {status};
}

} // namespace lesh::runtime
