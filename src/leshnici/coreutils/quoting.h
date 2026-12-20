#pragma once

#include "leshnici/coreutils/flavor.h"
#include "leshtl/small_string.h"
#include "substrate/grapheme.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

// `ls`'s quoting styles (#222, #181's ticket 4/7): gnulib quotearg's
// `quotearg_buffer_restyled`, ported whole for the styles `ls` actually emits
// and MEASURED against the GNU coreutils 9.11 on this machine's PATH (and again
// against 9.12 for #266, whose `-m` comma and newline rules live in ls.cpp),
// byte for byte over an `od -c` differential (names with spaces, quotes, newlines, tabs,
// every shell special, and bytes >= 0x80 under both `LC_ALL=C` and
// `LC_ALL=en_US.UTF-8`).
//
// IT LIVES IN A HEADER, NOT IN ls.cpp, for one reason: the tty DEFAULT is a
// flavour decision (see `default_quote_style` below and flavor.h), and the
// flavour rule is that BOTH sides compile and are asserted in one test binary -
// so the tests need to reach the same functions `ls` calls, with the flavour a
// template parameter rather than the build's.
//
// THE ONE STANDING DIVERGENCE FROM gnulib IS THE LOCALE, and it is the tree's
// rather than this file's: quotearg asks `mbrtoc32` and `c32isprint` against
// the process locale, so what gls does to a byte >= 0x80 depends on LC_CTYPE -
// under `LC_ALL=C` every such byte is undecodable and gets escaped, under a
// UTF-8 locale `é` stays raw. This shell never calls `setlocale` and treats
// every name as UTF-8 everywhere (#108's width tables, `-q`'s substitution, the
// editor), so this file does too: a well-formed, printable UTF-8 sequence is
// copied through and everything else - a stray byte, an overlong, a control -
// is what gets escaped. That is gls's UTF-8-locale answer, measured; only under
// `LC_ALL=C` do the two disagree, and there gls's own answer is the one that
// blanks every accented name on the machine.
//
// "PRINTABLE" IS A CODEPOINT TEST, NOT A TABLE: the C0 controls, DEL and the C1
// range escape, everything else valid stays raw. `c32isprint` would also escape
// some format and unassigned codepoints (U+200B and friends); this shell has no
// locale tables to ask and the width machinery already treats those as text, so
// they pass through - a divergence visible only for names nobody can type.

namespace lesh::leshnici::coreutils {

// coreutils' `quoting_style_args`, minus `c-maybe`, which `ls` accepts but no
// ticket has asked for: a spelling REFUSED today and accepted later is the safe
// shape of that absence (the same shape `--time=birth` has in the time words).
// `undecided` is the parse-time state every mode-group field here starts in;
// `quote_name` treats it as `literal` and `resolve` is where it stops existing.
enum class quote_style : std::uint8_t {
	undecided,
	literal,              // -N, --literal; --zero writes it as a companion
	shell,                // quote only where a shell would need it
	shell_always,         // quote every name
	shell_escape,         // shell, plus $'\t' escapes for what a tty would eat
	shell_escape_always,  // both of the above
	c,                    // -Q, --quote-name: "..." with C escapes
	escape,               // -b, --escape: the C escapes, no outer quotes
	locale,               // '...' with C escapes; see the divergence note below
	clocale,              // "..." with C escapes, which in this shell IS `c`
};

// THE TTY DEFAULT IS THE FLAVOUR'S (#181 owner decision, 2026-08-31): gnu is
// coreutils >= 8.25, whose interactive default is shell-escape; bsd is #180's
// POSIX reading - raw bytes, with `-q`'s question marks doing the terminal's
// protecting. Into a pipe both write literal bytes, because a `?` or a quote
// written where a script reads names back corrupts the very thing listed.
// Explicit flags and `QUOTING_STYLE` override either - only the DEFAULT moves.
template <g_flavor F>
[[nodiscard]] constexpr quote_style default_quote_style(bool a_terminal) noexcept {
	return F == g_flavor::gnu && a_terminal ? quote_style::shell_escape
	                                        : quote_style::literal;
}

namespace quote_detail {

// The characters that force a shell style to quote, at any position. This is
// quotearg's own case list - `]`, `{`, `}`, `%`, `+`, `,`, `-`, `.`, `/`, `:`
// and `_` are deliberately absent from it, and `#`/`~` count only at the start
// of a name (they are comment and home only there), which the scanner handles
// by position. `\t`/`\n`/`\r` are here and the other controls are not: quotearg
// routes exactly those three through `c_and_shell_escape`, so `a\tb` quotes
// under plain `shell` while `a\ab` passes raw - measured, not guessed.
[[nodiscard]] constexpr bool shell_special(unsigned char c) noexcept {
	switch (c) {
	case '\t': case '\n': case '\r':
	case ' ': case '!': case '"': case '$': case '&': case '(': case ')':
	case '*': case ';': case '<': case '=': case '>': case '?': case '[':
	case '\\': case '^': case '`': case '|':
		return true;
	default:
		return false;
	}
}

// gnulib's `c_and_shell_quote_compat` for one ASCII byte: may this character
// sit inside "double quotes" with nothing done to it? The set is quotearg's
// no-problem list plus space, the quote itself and `@` - and NOT the shell
// specials, so a name holding a quote AND a `*` takes the '\'' form even though
// a `*` is harmless inside double quotes. That conservatism is gnulib's and is
// reproduced because the differential sees it: `a'b` is `"a'b"` and `a'*b` is
// `'a'\''*b'`, measured.
[[nodiscard]] constexpr bool double_quote_compat(unsigned char c) noexcept {
	if (c == ' ' || c == '\'' || c == '@')
		return true;
	if (('0' <= c && c <= '9') || ('A' <= c && c <= 'Z') || ('a' <= c && c <= 'z'))
		return true;
	switch (c) {
	case '%': case '+': case ',': case '-': case '.': case '/': case ':':
	case ']': case '_':
		return true;
	default:
		return false;
	}
}

// The seven C mnemonics. Everything else unprintable is three-digit octal, and
// three digits ALWAYS - `\0011` would smuggle a digit into the escape.
[[nodiscard]] constexpr char mnemonic(unsigned char c) noexcept {
	switch (c) {
	case '\a': return 'a';
	case '\b': return 'b';
	case '\f': return 'f';
	case '\n': return 'n';
	case '\r': return 'r';
	case '\t': return 't';
	case '\v': return 'v';
	default: return '\0';
	}
}

[[nodiscard]] constexpr bool printable_codepoint(char32_t cp) noexcept {
	return !(cp < 0x20 || cp == 0x7F || (0x80 <= cp && cp <= 0x9F));
}

// One walk, three answers: does a `shell`/`shell-escape` name need quoting at
// all, does it hold a single quote, and is every character double-quote
// compatible. The first is quotearg's elide pass, the other two feed the form
// choice in `write_shell_always` - which re-runs the walk, because a name is
// short and a shared struct would couple the two functions over three bools.
struct shell_scan {
	bool needs_quoting = false;
	bool has_single_quote = false;
	bool all_double_quote_compat = true;
};

[[nodiscard]] inline shell_scan scan_for_shell(std::string_view name, bool escapes,
                                               std::string_view force) {
	shell_scan seen;
	// An empty name is `''` - quotearg's `len == 0` force. A filesystem never
	// hands one over, but a symlink's target can be anything readlink says.
	if (name.empty()) {
		seen.needs_quoting = true;
		return seen;
	}
	if (name.front() == '#' || name.front() == '~')
		seen.needs_quoting = true;
	// `{` and `}` are special only ISOLATED - a brace expansion is `{a,b}`, and
	// a bare brace is the degenerate one worth defending against.
	if (name.size() == 1 && (name.front() == '{' || name.front() == '}'))
		seen.needs_quoting = true;

	std::size_t i = 0;
	while (i < name.size()) {
		const unsigned char c = static_cast<unsigned char>(name[i]);
		if (c < 0x80) {
			if (!force.empty() && force.find(static_cast<char>(c)) != std::string_view::npos)
				seen.needs_quoting = true;
			if (c == '\'') {
				seen.has_single_quote = true;
				seen.needs_quoting = true;
			} else if (c == ' ') {
				seen.needs_quoting = true;  // and compat: `a' b` is `"a' b"`
			} else if (shell_special(c)) {
				seen.needs_quoting = true;
				seen.all_double_quote_compat = false;
			} else if (c < 0x20 || c == 0x7F) {
				// A control outside \t\n\r: plain `shell` passes it RAW and
				// unquoted (gls does, measured - `a\ab` and `a\001b` go through
				// untouched), and only the escaping styles turn it into a reason
				// to quote.
				seen.all_double_quote_compat = false;
				if (escapes)
					seen.needs_quoting = true;
			} else if (!double_quote_compat(c) &&
			           !((c == '#' || c == '~') && i == 0) &&
			           !((c == '{' || c == '}') && name.size() == 1)) {
				seen.all_double_quote_compat = false;
			}
			++i;
			continue;
		}
		const grapheme::decoded d = grapheme::decode(name, i);
		const std::size_t length = d.length == 0 ? 1 : d.length;
		if (!(d.valid && printable_codepoint(d.cp))) {
			seen.all_double_quote_compat = false;
			if (escapes)
				seen.needs_quoting = true;
		}
		i += length;
	}
	return seen;
}

// The C family: `c` and `clocale` wrap in `"`, `locale` wraps in `'`, `escape`
// wraps in nothing - one writer, because the escapes are identical and only the
// quote character (which is itself escaped where it appears) differs. `force`
// is gnulib's `quote_these_too`: under a backslash style its members get a
// backslash of their own, which is where `-b`'s `a\ b` and `-F -Q`'s `"x\=y"`
// come from.
inline void write_c_family(std::string_view name, char quote, std::string_view force,
                           tl::small_string& out) {
	const auto octal = [&out](unsigned char b) {
		out.push_back('\\');
		out.push_back(static_cast<char>('0' + (b >> 6)));
		out.push_back(static_cast<char>('0' + ((b >> 3) & 7)));
		out.push_back(static_cast<char>('0' + (b & 7)));
	};
	if (quote != '\0')
		out.push_back(quote);
	std::size_t i = 0;
	while (i < name.size()) {
		const unsigned char c = static_cast<unsigned char>(name[i]);
		if (c < 0x80) {
			if (const char m = mnemonic(c); m != '\0') {
				out.push_back('\\');
				out.push_back(m);
			} else if (c == '\\' || (quote != '\0' && c == static_cast<unsigned char>(quote))) {
				out.push_back('\\');
				out.push_back(static_cast<char>(c));
			} else if (c < 0x20 || c == 0x7F) {
				octal(c);
			} else if (!force.empty() &&
			           force.find(static_cast<char>(c)) != std::string_view::npos) {
				out.push_back('\\');
				out.push_back(static_cast<char>(c));
			} else {
				out.push_back(static_cast<char>(c));
			}
			++i;
			continue;
		}
		const grapheme::decoded d = grapheme::decode(name, i);
		const std::size_t length = d.length == 0 ? 1 : d.length;
		if (d.valid && printable_codepoint(d.cp))
			out.append(name.substr(i, length));
		else
			// The WHOLE sequence, byte by byte - quotearg's own rule ("we can't
			// easily escape single characters within it"), and also the only
			// answer for a stray byte that never was a sequence.
			for (std::size_t j = 0; j < length; ++j)
				octal(static_cast<unsigned char>(name[i + j]));
		i += length;
	}
	if (quote != '\0')
		out.push_back(quote);
}

// `shell-always` and `shell-escape-always`, which are also where a forced
// `shell`/`shell-escape` lands.
//
// THE DOUBLE-QUOTE FORM IS A RESTART AS `c`: when the name holds a single quote
// and every character is double-quote compatible, gnulib re-runs itself with
// `c_quoting_style` - that is the whole story of `"a'b"`, and it is why the
// form carries C escaping (of which such a name needs none) rather than shell
// semantics. Otherwise the form is `'...'` with each quote spelled `'\''` and,
// under the escaping style, each unprintable byte spelled inside a `$'...'`
// group that CONSECUTIVE escapes share: `é` as two undecodable bytes is one
// `$'\303\251'`, not two groups, measured.
inline void write_shell_always(std::string_view name, bool escapes, std::string_view force,
                               tl::small_string& out) {
	const shell_scan seen = scan_for_shell(name, escapes, force);
	if (seen.has_single_quote && seen.all_double_quote_compat) {
		write_c_family(name, '"', force, out);
		return;
	}

	out.push_back('\'');
	bool pending = false;  // inside an open $'...' group
	const auto escape_byte = [&out, &pending](unsigned char b) {
		if (!pending) {
			out.append("'$'");
			pending = true;
		}
		out.push_back('\\');
		if (const char m = mnemonic(b); m != '\0') {
			out.push_back(m);
		} else {
			out.push_back(static_cast<char>('0' + (b >> 6)));
			out.push_back(static_cast<char>('0' + ((b >> 3) & 7)));
			out.push_back(static_cast<char>('0' + (b & 7)));
		}
	};
	const auto normal = [&out, &pending](char ch) {
		if (pending) {
			out.append("''");
			pending = false;
		}
		out.push_back(ch);
	};
	std::size_t i = 0;
	while (i < name.size()) {
		const unsigned char c = static_cast<unsigned char>(name[i]);
		if (c == '\'') {
			// `'\''` closes whatever is open - the outer quote or a $' group -
			// escapes the quote, and reopens, which is why it does not go through
			// `normal`.
			out.append("'\\''");
			pending = false;
			++i;
			continue;
		}
		if (c < 0x80) {
			if (escapes && (c < 0x20 || c == 0x7F))
				escape_byte(c);
			else
				normal(static_cast<char>(c));
			++i;
			continue;
		}
		const grapheme::decoded d = grapheme::decode(name, i);
		const std::size_t length = d.length == 0 ? 1 : d.length;
		if (escapes && !(d.valid && printable_codepoint(d.cp)))
			for (std::size_t j = 0; j < length; ++j)
				escape_byte(static_cast<unsigned char>(name[i + j]));
		else
			for (std::size_t j = 0; j < length; ++j)
				normal(name[i + j]);
		i += length;
	}
	// One quote whether or not a $' group is open: it closes either.
	out.push_back('\'');
}

} // namespace quote_detail

// The quote pass. Returns true when `out` now holds the name as printed;
// false when the name passes through untouched - which is every name on a
// normal filesystem under the elide styles, and is also the `quoted` fact the
// alignment pad reads (see ls.cpp). `out` is a caller-owned scratch: it is
// cleared and refilled, never reallocated once it has seen the block's longest
// name, which is the no-per-name-allocation rule this file inherits.
//
// `force` is gnulib's `quote_these_too` as the small set `ls` actually uses:
// a space under `-b`, the indicator characters under `-F`/`--file-type`, a
// colon for the `-R` headers. Under the elide shell styles a member's presence
// FORCES quoting and then plays no further part - gnulib's force path passes
// NULL down, "since the addition of outer quotes sufficiently quotes the
// specified characters" - while the always styles carry it through to the
// C-form restart, exactly as quotearg forwards it.
[[nodiscard]] inline bool quote_name(std::string_view name, quote_style style,
                                     std::string_view force, tl::small_string& out) {
	using quote_detail::write_c_family;
	using quote_detail::write_shell_always;
	switch (style) {
	case quote_style::undecided:
	case quote_style::literal:
		return false;
	case quote_style::shell:
	case quote_style::shell_escape: {
		const bool escapes = style == quote_style::shell_escape;
		if (!quote_detail::scan_for_shell(name, escapes, force).needs_quoting)
			return false;
		out.clear();
		write_shell_always(name, escapes, /*force=*/{}, out);
		return true;
	}
	case quote_style::shell_always:
	case quote_style::shell_escape_always:
		out.clear();
		write_shell_always(name, style == quote_style::shell_escape_always, force, out);
		return true;
	case quote_style::c:
	case quote_style::clocale:
		// `clocale` IS `c` here and that is an argued rendering, not a gap: the
		// two differ only through the message catalog's quotation marks, and a
		// shell that never calls `setlocale` has the C locale's - where gnulib's
		// own fallback is `"` for clocale. `locale` gets that fallback's `'`.
		out.clear();
		write_c_family(name, '"', force, out);
		return true;
	case quote_style::locale:
		out.clear();
		write_c_family(name, '\'', force, out);
		return true;
	case quote_style::escape:
		out.clear();
		write_c_family(name, '\0', force, out);
		return true;
	}
	return false;
}

} // namespace lesh::leshnici::coreutils
