#pragma once
#include <array>
#include <cstdint>
#include "leshtl/string.h"
#include <string_view>
#include "leshtl/vector.h"

namespace lesh::file_palette {

// THE FILE PALETTE, GENERALIZED OUT OF `ls` (#228). `parse_ls_color`,
// `get_funky_string` and `parsecolors` - coreutils' and file_cmds' colour
// parsers, ported whole for #224/#225 and MEASURED there byte-for-byte - moved
// here from `src/leshnici/coreutils/ls.cpp` so that anything that shows a
// filename can wear the same colours. The layering goes
// `substrate <- {syntax <- runtime, leshper} <- ui <- leshnici`, and the second
// reader (#229's completion pager) lives BELOW leshnici and could not reach a
// parser that stayed there - exactly #218's argument for putting the collation
// helper in this directory ("`ls` is not the last reader"). The MOVE is
// behaviour-preserving: the parsers are the same functions, the precedence is
// the same seam, and `ls`'s #224/#225 colour tests pass unchanged.
//
// **THIS FACILITY NEVER CALLS `getenv`, AND THAT IS THE ONE CONSTRAINT THAT
// MUST SURVIVE EVERY FUTURE EDIT.** The shell copies `environ` into
// `shell_state` at startup and NEVER syncs exports back (#218 recorded it), so
// a `getenv("LS_COLORS")` here would silently disagree with the `ls` builtin
// the moment a user runs `export LS_COLORS=...` - two palettes in one screen,
// and the bug would be invisible until it wasn't. So the four variables are
// ARGUMENTS: every caller supplies them from wherever it legitimately knows
// them - `ls` from `state.lookup`, the ui from `shell_state_knowledge`. Do not
// add a zero-argument convenience overload; the convenience is the divergence.
//
// SET-VS-UNSET RIDES ON `string_view::data()`, the same convention
// `kDefaultColors` below already uses for its slots: `data() == nullptr` is
// UNSET, empty-but-non-null is SET-EMPTY, and the two are semantically
// different at every level of this file. `LS_COLORS=''` falls through to
// LSCOLORS where unset LS_COLORS also does - but an `ec=` SET-EMPTY slot
// writes nothing where UNSET `ec` falls back to lc+rs+rc, and an `ln=`
// set-empty still wraps the name in `\033[m` where unset `mi` wraps nothing.
// All of those are coreutils' own `string != NULL` tests, reproduced through
// `data() != nullptr`, and all measured on #224.
//
// THE PRECEDENCE IS #181's OWNER DECISION and no caller re-litigates it:
// LS_COLORS set non-empty wins and is honoured VERBATIM (it is the user's
// environment, not a style grammar of ours); else LSCOLORS set non-empty -
// BYPASSING the COLORTERM/TERM gate, because a user who SET the variable said
// what they want, on a dumb TERM as anywhere; else the built-in defaults
// behind the gate (colour survives only where COLORTERM says anything at all
// or TERM matches dircolors' database). An unparsable LS_COLORS poisons the
// WHOLE variable quietly - `live` comes back false and the slots are the
// defaults - while LSCOLORS is forgiving per position, parsecolors' own
// recovery. Nothing from leshper's style grammar or `LESH_COLOR_*` enters
// here: the theme is the other input to a RENDERER (#229), never to this
// parser.
//
// THE DEFAULTS ARE INDICES, NOT COLOURS (owner instruction on #181, restated
// on #224): every built-in sequence names a slot in the USER'S terminal
// palette - `34` is "your fourth colour", whatever the terminal maps it to -
// and that relativity is the feature. Nothing here is a hex value or an RGB
// triple, and nothing ever will be; a user who wants different colours sets
// the variable this parser honours verbatim.

// coreutils' `enum indicator_no`, in its order - the order matters because the
// key table and the default table in `file_palette.cpp` are parallel to it,
// exactly as ls.c's `indicator_name` and `color_indicator` are.
enum class color_kind : std::uint8_t {
	left,        // lc: left of every sequence, "\033["
	right,       // rc: right of every sequence, "m"
	end,         // ec: end colour - REPLACES lc+rs+rc when set
	reset,       // rs: reset to ordinary colours
	normal,      // no: normal (non-name) text
	file,        // fi
	dir,         // di
	link,        // ln - the one whose sequence may be the word `target`
	fifo,        // pi
	sock,        // so
	block,       // bd
	character,   // cd
	missing,     // mi: the target of a dangling symlink, long format
	orphan,      // or: the dangling symlink itself
	exec,        // ex
	door,        // do: Solaris; the mode never arises here, the key still parses
	setuid,      // su
	setgid,      // sg
	sticky,      // st
	other_writable,         // ow
	sticky_other_writable,  // tw
	capability,  // ca: needs a per-entry xattr read; dircolors disables it by
	             // default and no caller here classifies it
	multi_hardlink,  // mh
	clear_line,      // cl: clear to end of line, after a name that may wrap
};
inline constexpr std::size_t kColorKinds = 24;

// One `*.ext=seq` entry, views over the palette's processed-byte buffer. The
// flags are ls.c's postprocess: `exact` when two same-length extensions differ
// only by case AND name different sequences (then each matches its own case
// only), `ignore` when precedence makes an entry unreachable.
struct color_ext {
	std::string_view ext{};
	std::string_view seq{};
	bool exact = false;
	bool ignore = false;
};

// ls.c's `is_colored`: unset and empty are no colour, and so are `0` and `00` -
// the SGR reset spelled out - which is what lets `ex=00` hand executables back
// to the extension entries, measured on #224.
[[nodiscard]] constexpr bool sequence_colors(std::string_view s) noexcept {
	if (s.empty())
		return false;
	if (s.size() <= 2) {
		bool all_zero = true;
		for (const char c : s)
			all_zero = all_zero && c == '0';
		if (all_zero)
			return false;
	}
	return true;
}

// Which of the three sources ANSWERED - informative for a renderer that wants
// to say so, never a second way to read the slots: everything downstream reads
// `color`/`exts` and must not ask where they came from (#224's seam contract).
enum class source : std::uint8_t {
	ls_colors,  // LS_COLORS set non-empty (live=false means it was unparsable)
	lscolors,   // LSCOLORS set non-empty, per-position recovery already applied
	defaults,   // the built-in table (live=false means the gate refused)
};

// THE RESOLVED PALETTE. Slots + extension entries, which is the whole surface
// a renderer needs: classify a file to a `color_kind` yourself (only the
// caller knows its stat model - `ls` has modes and link targets, the pager has
// four kinds), then read the slot, trying `match_extension` first for a plain
// file. The views point into `.rodata` or into `buf`, which holds every
// processed byte of the variable in ONE allocation reserved up front -
// coreutils' own bound ("any possible LS_COLORS string will not generate a
// color_buf longer than itself") is what guarantees the buffer never moves
// under the views. The struct is openly aggregate on purpose: `resolve` below
// is the only writer, and a private section would just be nine friends.
struct palette {
	std::array<std::string_view, kColorKinds> color{};
	lesh::tl::vector<color_ext> exts;     // head-first: later definitions win
	bool link_as_target = false;      // `ln=target`, the one sequence that is a WORD
	bool live = true;                 // false: poisoned LS_COLORS, or gate-refused defaults
	source from = source::defaults;
	lesh::tl::string buf;               // owns every processed sequence the views point into

	[[nodiscard]] std::string_view seq(color_kind k) const noexcept {
		return color[static_cast<std::size_t>(k)];
	}
	[[nodiscard]] bool colored(color_kind k) const noexcept { return sequence_colors(seq(k)); }
	// The `*.ext` match, ls.c's suffix walk whole: entries are already
	// head-first, `exact` and `ignore` are the postprocess's, and the
	// case-insensitive half folds ASCII only (gnulib's c_strncasecmp - a
	// multibyte extension folds nothing, coreutils' behaviour too). Null when
	// nothing matched; a matched entry's `seq` may be set-empty, and the
	// caller keeps the distinction exactly as it keeps it for slots.
	[[nodiscard]] const color_ext* match_extension(std::string_view name) const noexcept;
};

// THE BUILT-IN PALETTE AS A `palette`: coreutils' `color_indicator[]` defaults
// verbatim, no extension entries, live. This is the object to hold before any
// resolution has happened - `ls` points at it from construction so `seq()` is
// never a null dereference - and it is what `resolve` hands back content-wise
// when neither variable is set.
[[nodiscard]] const palette& defaults() noexcept;

// THE RESOLUTION, CACHED ON ITS ARGUMENTS - the shape `substrate/collate.cpp`
// proved, minus the `getenv`: the KEY IS THE FOUR ARGUMENTS (bytes AND
// set-ness), never the environment. A hit is four `string_view` comparisons
// and zero allocation - the completion pager resolves on every Tab press, and
// a Tab must not re-parse LS_COLORS - and a miss re-parses and REPLACES the
// cached palette, freeing the old one. ONE THREAD, so the cache needs no lock:
// since #145 the shell is a single thread running cooperative stackful fibers
// (ADR-0011), and a fiber cannot be preempted between the read and the write.
//
// **THE REFERENCE IS VALID UNTIL THE NEXT `resolve` WITH DIFFERENT
// ARGUMENTS.** Hold it for one paint or one listing - work that does not
// yield - and re-resolve per use rather than caching it across fiber
// switches; a hit is too cheap to be worth a dangling view. This is
// `collate::locale()`'s contract with the same justification.
//
// Each argument: `data() == nullptr` is UNSET, empty-but-non-null SET-EMPTY.
// `term`/`colorterm` gate only the DEFAULTS row (dircolors' database via
// fnmatch, COLORTERM's any-value-at-all test); a set variable bypasses them.
[[nodiscard]] const palette& resolve(std::string_view ls_colors, std::string_view lscolors,
                                     std::string_view term, std::string_view colorterm);

} // namespace lesh::file_palette
