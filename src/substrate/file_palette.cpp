#include "substrate/file_palette.h"

#include "substrate/numeric.h"

#include <algorithm>
#include <cstring>
#include <fnmatch.h>

// The parsers below are #224's and #225's, moved whole from
// `src/leshnici/coreutils/ls.cpp` (#228) - the only edits are the ones the new
// home forces: the palette's state is a `palette&` parameter instead of lister
// members, and the environment arrives as arguments instead of `state.lookup`
// (see the header on why that constraint is load-bearing). Every behavioural
// claim in the comments was MEASURED on those tickets against GNU coreutils
// 9.11 (re-measured against 9.12 for #266) and apple file_cmds' /bin/ls, byte
// for byte; nothing here re-measures, because nothing here re-decides.

namespace lesh::file_palette {

namespace {

// Parallel to `color_kind`, exactly as ls.c's `indicator_name` is parallel to
// its `color_indicator`.
constexpr char kColorNames[kColorKinds][2] = {
	{'l', 'c'}, {'r', 'c'}, {'e', 'c'}, {'r', 's'}, {'n', 'o'}, {'f', 'i'},
	{'d', 'i'}, {'l', 'n'}, {'p', 'i'}, {'s', 'o'}, {'b', 'd'}, {'c', 'd'},
	{'m', 'i'}, {'o', 'r'}, {'e', 'x'}, {'d', 'o'}, {'s', 'u'}, {'s', 'g'},
	{'s', 't'}, {'o', 'w'}, {'t', 'w'}, {'c', 'a'}, {'m', 'h'}, {'c', 'l'},
};

// A DEFAULT VIEW WITH NULL DATA MEANS UNSET, and the distinction is
// load-bearing rather than pedantic: `ec` unset falls back to lc+rs+rc while
// `ec=` set-empty writes nothing at all, and an `ln=` set-empty still wraps the
// name in `\033[m` where unset `mi` wraps nothing - all coreutils' own
// `string != NULL` tests, reproduced through `data() != nullptr`.
constexpr std::array<std::string_view, kColorKinds> kDefaultColors{{
	"\033[",   // lc
	"m",       // rc
	{},        // ec
	"0",       // rs
	{},        // no
	{},        // fi
	"01;34",   // di
	"01;36",   // ln
	"33",      // pi
	"01;35",   // so
	"01;33",   // bd
	"01;33",   // cd
	{},        // mi
	{},        // or
	"01;32",   // ex
	"01;35",   // do
	"37;41",   // su
	"30;43",   // sg
	"37;44",   // st
	"34;42",   // ow
	"30;42",   // tw
	{},        // ca
	{},        // mh
	"\033[K",  // cl
}};

[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

// gnulib's `c_strncasecmp` as the equality the extension match needs: ASCII
// case only, byte for byte, whatever the bytes are - a multibyte extension
// folds nothing, which is coreutils' behaviour too.
[[nodiscard]] bool ascii_case_equal(std::string_view a, std::string_view b) noexcept {
	if (a.size() != b.size())
		return false;
	for (std::size_t i = 0; i < a.size(); ++i)
		if (ascii_lower(a[i]) != ascii_lower(b[i]))
			return false;
	return true;
}

// ls.c's `get_funky_string`: one token of LS_COLORS, with the escape grammar -
// `\ooo` octal, `\xHH` hex, the seven C mnemonics plus `\e` (escape), `\?`
// (delete) and `\_` (space), any other escaped byte itself, and `^X` caret
// controls (`^?` is delete). `equals_end` is the extension-name mode, where an
// unescaped `=` ends the token as `:` always does. The PROCESSED bytes are
// appended to `buf`; false is coreutils' ST_ERROR - a `\` or `^` the grammar
// cannot finish - after which the whole variable is unusable (see the caller).
[[nodiscard]] bool funky_string(std::string_view src, std::size_t& i, bool equals_end,
                                tl::string& buf, std::size_t& count) {
	const std::size_t start = buf.size();
	for (;;) {
		const char c = i < src.size() ? src[i] : '\0';
		if (c == '\0' || c == ':' || (c == '=' && equals_end))
			break;
		if (c == '^') {
			++i;
			const char n = i < src.size() ? src[i] : '\0';
			if (n >= '@' && n <= '~') {
				buf.push_back(static_cast<char>(n & 037));
				++i;
			} else if (n == '?') {
				buf.push_back('\177');
				++i;
			} else {
				return false;
			}
			continue;
		}
		if (c != '\\') {
			buf.push_back(c);
			++i;
			continue;
		}
		++i;
		const char n = i < src.size() ? src[i] : '\0';
		if (n == '\0')
			return false;
		if (n >= '0' && n <= '7') {
			// Octal, as many digits as follow - the accumulator wraps into a byte
			// exactly as ls.c's `char num` does, but in unsigned arithmetic the
			// sanitizers have nothing to say about.
			unsigned value = static_cast<unsigned>(n - '0');
			++i;
			while (i < src.size() && src[i] >= '0' && src[i] <= '7') {
				value = (value << 3) + static_cast<unsigned>(src[i] - '0');
				++i;
			}
			buf.push_back(static_cast<char>(value & 0xFF));
			continue;
		}
		if (n == 'x' || n == 'X') {
			// Hex; no digits at all still writes the zero byte, ls.c's own shape.
			unsigned value = 0;
			++i;
			while (i < src.size()) {
				const int digit = digit_value(src[i], 16);
				if (digit < 0)
					break;
				value = (value << 4) + static_cast<unsigned>(digit);
				++i;
			}
			buf.push_back(static_cast<char>(value & 0xFF));
			continue;
		}
		char translated;
		switch (n) {
		case 'a': translated = '\a'; break;
		case 'b': translated = '\b'; break;
		case 'e': translated = '\033'; break;
		case 'f': translated = '\f'; break;
		case 'n': translated = '\n'; break;
		case 'r': translated = '\r'; break;
		case 't': translated = '\t'; break;
		case 'v': translated = '\v'; break;
		case '?': translated = '\177'; break;
		case '_': translated = ' '; break;
		default: translated = n; break;  // `\\`, `\:`, `\=`, `\^`, anything
		}
		buf.push_back(translated);
		++i;
	}
	count = buf.size() - start;
	return true;
}

// LS_COLORS, VERBATIM (#224): ls.c's parse_ls_color as one pass over the
// shell's variable. Two-letter keys against `kColorNames`, `*ext=seq` entries,
// the escape grammar in `funky_string` - and false is coreutils' "unparsable
// value for LS_COLORS environment variable": an unknown prefix or a broken
// escape poisons the WHOLE variable and colour is turned off, not the one
// entry skipped. That refusal is behavioural and is kept; the stderr warning
// beside it is not (#224's decision, for ls's `terminal_width` reason about
// COLUMNS) - a diagnostic on every listing of a session whose environment is
// junk is worse than the plain listing it falls back to.
[[nodiscard]] bool parse_ls_colors(palette& p, std::string_view text) {
	p.buf.clear();
	p.buf.reserve(text.size());
	p.exts.clear();

	std::size_t i = 0;
	while (i < text.size()) {
		if (text[i] == ':') {
			++i;
			continue;
		}
		std::size_t count = 0;
		if (text[i] == '*') {
			++i;
			color_ext entry;
			const std::size_t ext_at = p.buf.size();
			if (!funky_string(text, i, /*equals_end=*/true, p.buf, count))
				return false;
			entry.ext = std::string_view{p.buf}.substr(ext_at, count);
			if (i >= text.size() || text[i] != '=')
				return false;
			++i;
			const std::size_t seq_at = p.buf.size();
			if (!funky_string(text, i, /*equals_end=*/false, p.buf, count))
				return false;
			entry.seq = std::string_view{p.buf}.substr(seq_at, count);
			p.exts.push_back(entry);
			continue;
		}
		// A two-letter key. Anything else - one letter, a third before the `=`,
		// a name not in the table - is the unrecognized prefix that poisons the
		// variable.
		if (i + 2 >= text.size() || text[i + 2] != '=')
			return false;
		std::size_t which = kColorKinds;
		for (std::size_t k = 0; k < kColorKinds; ++k)
			if (kColorNames[k][0] == text[i] && kColorNames[k][1] == text[i + 1]) {
				which = k;
				break;
			}
		if (which == kColorKinds)
			return false;
		i += 3;
		const std::size_t at = p.buf.size();
		if (!funky_string(text, i, /*equals_end=*/false, p.buf, count))
			return false;
		p.color[which] = std::string_view{p.buf}.substr(at, count);
	}

	// LATER DEFINITIONS WIN. ls.c gets this by PREPENDING each `*.ext` to its
	// linked list and matching head-first; a reversed vector is the same list.
	std::reverse(p.exts.begin(), p.exts.end());

	// ls.c's postprocess, ported whole: a duplicate spelling later in the walk
	// (= earlier in the variable) is unreachable and marked `ignore`; two CASES
	// of one extension naming DIFFERENT sequences make both exact-match, so
	// `*.tar=01;31:*.TAR=01;33` colours `x.tar` and `X.TAR` and leaves `x.TaR`
	// alone - all measured.
	for (std::size_t a = 0; a < p.exts.size(); ++a) {
		color_ext& one = p.exts[a];
		if (one.ignore)
			continue;
		bool case_ignored = false;
		for (std::size_t b = a + 1; b < p.exts.size(); ++b) {
			color_ext& two = p.exts[b];
			if (two.ignore || one.ext.size() != two.ext.size())
				continue;
			if (one.ext == two.ext) {
				two.ignore = true;
			} else if (ascii_case_equal(one.ext, two.ext)) {
				if (case_ignored) {
					two.ignore = true;
				} else if (one.seq == two.seq) {
					two.ignore = true;
					case_ignored = true;
				} else {
					one.exact = true;
					two.exact = true;
				}
			}
		}
	}

	// `ln=target`: the one sequence that is a WORD. The symlink takes its
	// TARGET's colour, which the caller's classification reads through
	// file_or_link_mode's rule, and a dangling link falls to `or` - or to
	// nothing, when `or` is unset, which is measured and looks odd on purpose.
	if (p.seq(color_kind::link) == "target")
		p.link_as_target = true;
	return true;
}

// LSCOLORS (#225): apple/FreeBSD ls's `parsecolors` (file_cmds print.c), the
// seam's second parser. The variable is 11 positions of fg/bg letter pairs -
// `a`-`h` name palette indices 0-7, `A`-`H` the same bold, `x` the terminal's
// default - and the parser is FORGIVING where LS_COLORS' is poisonous, because
// parsecolors is: a string shorter than 22 characters falls back to the
// BUILT-IN pair per missing position (so `LSCOLORS=Ex` recolours directories
// and leaves the other ten slots BSD's), a legacy digit `0`-`7` still names its
// index, and any other byte reads as `x`. The warnx beside each of those in
// print.c is dropped (#225's decision); the RECOVERY is what is behavioural,
// and it is kept.
//
// Each position is translated to the equivalent SGR sequence and stored in the
// SAME slot LS_COLORS would fill, so everything downstream - a renderer's
// emission machinery, its classification - never asks where the palette came
// from. INDICES, NEVER RGB (the owner instruction kDefaultColors argues): bold
// is `1`, foreground `f` is `3f`, background `b` is `4b`, joined with `;` -
// the one SGR /bin/ls's termcap route writes as three sequences and its
// --color=always route as one, semantically identical either way.
//
// The 11 positions, in ls(1)'s documented order, named by the slot each fills.
// Position 10 is "writable+sticky" and 11 "writable, no sticky", which are
// GNU's `tw` and `ow` in that order. file_cmds' 12th pair (Darwin's dataless
// files) has no slot here because no caller classifies dataless - the pair
// parses by falling off the end of this table, exactly as a too-long
// LS_COLORS entry list would not.
constexpr std::size_t kLscolorsSlots = 11;
constexpr color_kind kLscolorsSlot[kLscolorsSlots] = {
	color_kind::dir,        // 1. directory
	color_kind::link,       // 2. symbolic link
	color_kind::sock,       // 3. socket
	color_kind::fifo,       // 4. pipe
	color_kind::exec,       // 5. executable
	color_kind::block,      // 6. block special
	color_kind::character,  // 7. character special
	color_kind::setuid,     // 8. setuid executable
	color_kind::setgid,     // 9. setgid executable
	color_kind::sticky_other_writable,  // 10. dir writable to others, sticky
	color_kind::other_writable,         // 11. dir writable to others, no sticky
};
// print.c's `defcolors`, first 11 pairs (the 12th, dataless `ah`, argued away
// above).
constexpr std::string_view kLscolorsDefaults = "exfxcxdxbxegedabagacad";

void parse_lscolors(palette& p, std::string_view text) {
	// BSD's model has no slot for plain files, orphans, missing targets, doors,
	// sticky-only directories, capabilities or hard links, and no extension
	// entries - so the GNU defaults for those go dark rather than leak into a
	// palette the user wrote in another grammar. A sticky-only directory
	// therefore wears the DIRECTORY colour, which is colortype's own answer,
	// and a dangling symlink wears `ln` (`or` unset keeps it there in the
	// caller's classification, and keeps ls's `_check_symlink_color` from
	// paying target stats nothing would read). The machinery slots -
	// lc/rc/ec/rs/no/cl - keep their defaults: they are how a renderer writes
	// ANY palette.
	for (const color_kind k : {color_kind::file, color_kind::missing, color_kind::orphan,
	                           color_kind::door, color_kind::sticky, color_kind::capability,
	                           color_kind::multi_hardlink})
		p.color[static_cast<std::size_t>(k)] = {};
	p.exts.clear();
	p.link_as_target = false;

	// The sequences live in `buf` like LS_COLORS' would; the bound is eleven of
	// the widest sequence a pair can make (`1;3f;4b`, seven bytes), reserved up
	// front so the buffer never moves under the views.
	p.buf.clear();
	p.buf.reserve(kLscolorsSlots * 7);
	for (std::size_t i = 0; i < kLscolorsSlots; ++i) {
		// The slot answers to THIS grammar now, whatever GNU default it held.
		p.color[static_cast<std::size_t>(kLscolorsSlot[i])] = {};
		// parsecolors' per-position fallback: a short string keeps the built-in
		// pair from this position on; an ODD length leaves a lone byte whose
		// partner reads as junk, which is print.c's own out-of-bounds NUL
		// answered the same way (`x`).
		char pair[2];
		if (text.size() <= 2 * i) {
			pair[0] = kLscolorsDefaults[2 * i];
			pair[1] = kLscolorsDefaults[2 * i + 1];
		} else {
			pair[0] = text[2 * i];
			pair[1] = 2 * i + 1 < text.size() ? text[2 * i + 1] : '\0';
		}
		bool bold = false;
		int index[2];
		for (int j = 0; j < 2; ++j) {
			const char c = pair[j];
			if (c >= 'a' && c <= 'h') {
				index[j] = c - 'a';
			} else if (c >= 'A' && c <= 'H') {
				index[j] = c - 'A';
				bold = true;
			} else if (c >= '0' && c <= '7') {
				index[j] = c - '0';  // the legacy spelling, honoured quietly
			} else {
				index[j] = -1;  // `x`, `X`, and parsecolors' answer to junk
			}
		}
		const std::size_t at = p.buf.size();
		if (bold)
			p.buf.push_back('1');
		for (int j = 0; j < 2; ++j) {
			if (index[j] < 0)
				continue;
			if (p.buf.size() != at)
				p.buf.push_back(';');
			p.buf.push_back(j == 0 ? '3' : '4');
			p.buf.push_back(static_cast<char>('0' + index[j]));
		}
		// A fully-default pair leaves the slot UNSET rather than set-empty:
		// /bin/ls still wraps such a name in a bare reset, and this renderer
		// deliberately writes nothing at all - `colored()` saying no is also
		// what keeps an `xx` setuid slot from eating the exec classification.
		if (p.buf.size() != at)
			p.color[static_cast<std::size_t>(kLscolorsSlot[i])] =
				std::string_view{p.buf}.substr(at);
	}
}

// dircolors' TERM database (dircolors.hin, coreutils 9.11; gls 9.12 agrees on
// every pattern and on a dozen terminals outside it, #266), the patterns
// `known_term_type` fnmatches TERM against. This is the GATE on the DEFAULT
// palette only: with LS_COLORS unset, colour survives only where COLORTERM is
// set non-empty or TERM names a terminal this list believes in - so
// `TERM=dumb ls --color=always` prints plain bytes, measured, while the same
// command with LS_COLORS set colours unconditionally.
constexpr std::string_view kColorTerms[] = {
	"Eterm", "ansi", "*color*", "con[0-9]*x[0-9]*", "cons25", "console",
	"cygwin", "*direct*", "dtterm", "gnome", "hurd", "jfbterm", "konsole",
	"kterm", "linux", "linux-c", "mlterm", "putty", "rxvt*", "screen*", "st",
	"terminator", "tmux*", "vt100", "vt220", "xterm*",
};

// The DEFAULT palette's gate, ls.c's known_term_type. TERM arrives as an
// argument (never `getenv` - see the header) and is copied out because
// fnmatch wants terminators.
[[nodiscard]] bool known_color_term(std::string_view term) {
	if (term.data() == nullptr || term.empty())
		return false;
	char name[64];
	if (term.size() >= sizeof name)
		return false;
	std::memcpy(name, term.data(), term.size());
	name[term.size()] = '\0';
	for (const std::string_view pattern : kColorTerms)
		if (::fnmatch(pattern.data(), name, 0) == 0)
			return true;
	return false;
}

// THE PALETTE SEAM (#224, for #225, generalized by #228). This function is the
// ONE place the palette's SOURCE is chosen, and the owner decision on #181
// (2026-08-31) is its spec: colour INPUT is source-based and
// flavour-independent - LS_COLORS honoured verbatim when set non-empty, else
// BSD's LSCOLORS (the 22-character fg/bg pairs), else the built-in table
// behind the COLORTERM/TERM gate. Set-empty falls through on BOTH variables -
// the two sources answer the one question the same way or the pair reads as an
// accident - and a SET variable bypasses the gate: a user who set it said what
// they want, on a dumb TERM as anywhere.
void resolve_into(palette& p, std::string_view ls_colors, std::string_view lscolors,
                  std::string_view term, std::string_view colorterm) {
	p.color = kDefaultColors;
	p.exts.clear();
	p.buf.clear();
	p.link_as_target = false;
	p.live = true;
	p.from = source::defaults;
	if (ls_colors.data() != nullptr && !ls_colors.empty()) {
		p.from = source::ls_colors;
		if (!parse_ls_colors(p, ls_colors)) {
			p.color = kDefaultColors;  // half-written keys must not leak through
			p.exts.clear();
			p.link_as_target = false;
			p.live = false;
		}
		return;
	}
	// LSCOLORS has no failure mode to handle: parsecolors recovers per
	// position (see parse_lscolors), never poisons.
	if (lscolors.data() != nullptr && !lscolors.empty()) {
		p.from = source::lscolors;
		parse_lscolors(p, lscolors);
		return;
	}
	const bool believable =
		(colorterm.data() != nullptr && !colorterm.empty()) || known_color_term(term);
	if (!believable)
		p.live = false;
}

// THE CACHE: the four key strings (bytes and set-ness) and the palette they
// resolved to. Process-wide mutable state, which is the argument that put this
// translation unit in the STATIC `lesh_substrate` (collate.cpp's reasoning:
// one TU has to own the word, or every linked target gets its own copy). One
// thread, cooperative fibers (ADR-0011) - no lock, and no preemption between
// the compare and the replace.
struct cache {
	bool have = false;
	bool set[4] = {};
	tl::string key[4];
	palette pal;
};
cache g_cache;

[[nodiscard]] bool key_matches(const cache& c, std::size_t i, std::string_view v) noexcept {
	if ((v.data() != nullptr) != c.set[i])
		return false;
	return !c.set[i] || v == c.key[i];
}

void key_store(cache& c, std::size_t i, std::string_view v) {
	c.set[i] = v.data() != nullptr;
	c.key[i].assign(c.set[i] ? v : std::string_view{});
}

} // namespace

const color_ext* palette::match_extension(std::string_view name) const noexcept {
	// The list is already head-first (later definitions win); `exact` and
	// `ignore` are parse_ls_colors' postprocess.
	for (const color_ext& entry : exts) {
		if (entry.ignore || entry.ext.size() > name.size())
			continue;
		const std::string_view tail = name.substr(name.size() - entry.ext.size());
		if (entry.exact ? tail == entry.ext : ascii_case_equal(tail, entry.ext))
			return &entry;
	}
	return nullptr;
}

const palette& defaults() noexcept {
	// Built on first use, never replaced: the object `resolve` has not yet
	// spoken for, and the one a caller may point at for a process lifetime.
	static const palette p = [] {
		palette d;
		d.color = kDefaultColors;
		return d;
	}();
	return p;
}

const palette& resolve(std::string_view ls_colors, std::string_view lscolors,
                       std::string_view term, std::string_view colorterm) {
	cache& c = g_cache;
	if (c.have && key_matches(c, 0, ls_colors) && key_matches(c, 1, lscolors) &&
	    key_matches(c, 2, term) && key_matches(c, 3, colorterm))
		return c.pal;
	key_store(c, 0, ls_colors);
	key_store(c, 1, lscolors);
	key_store(c, 2, term);
	key_store(c, 3, colorterm);
	// The keys are COPIES taken before the parse on purpose: the arguments are
	// views into the caller's tables, and the next lookup must not compare
	// against memory a `set` builtin has since moved.
	resolve_into(c.pal, ls_colors, lscolors, term, colorterm);
	c.have = true;
	return c.pal;
}

} // namespace lesh::file_palette
