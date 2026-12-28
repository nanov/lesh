#pragma once

#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {

// zsh's EXTENDED patterns: a second engine beside pattern.cpp's.
//
// pattern.cpp's matcher reads POSIX's grammar plus zsh's `(a|b)`, in two tight
// loops that a `case` or a trim runs hundreds of thousands of times a script.
// Nothing here touches them. This engine is reached only when a caller says the
// shell's options allow more (the DIALECT below) AND the pattern uses some of
// it - `needs_extended` decides that once per pattern - so a pattern without
// `#`, `^`, `~` or a `(#...)` flag still takes the old loops whatever the
// options are, and with extendedglob off nothing changes at all.
//
// THE GRAMMAR, as zsh's pattern.c compiles it:
//   x#  x##          zero or more, one or more, of the atom before
//   x(#cN,M)         between N and M of it (either bound optional)
//   ^x               anything except x, to the end of the branch
//   x~y~z            what x matches and neither y nor z does; binds looser
//                    than everything but `|`
//   (a|b)  a|b       alternation, inside a group or at the top
//   <N-M>            a run of digits valued in [N, M] (pattern_numeric)
//   (#i) (#l) (#I)   case-insensitive, lower matches upper, back to exact
//   (#b) (#B)        groups after it capture into match/mbegin/mend
//   (#m) (#M)        the whole match into MATCH/MBEGIN/MEND
//   (#s) (#e)        the start, the end of the subject
//   (#aN)            up to N errors, a character changed, missing, added or
//                    swapped with the next one
//   (#q...)          a glob qualifier: ignored by the matcher
//   @( *( +( ?( !(   ksh's forms (pattern_ksh)
//
// THE MATCHER is a backtracking walk of a node graph (Spencer's shape: each
// node knows its successor) with an explicit stack instead of recursion, and a
// VISITED bit per (node, position): a state that failed once fails again, so
// `(a#)#`, `(^x)#` and `*~*~*` are polynomial however they nest - the bound
// pattern.cpp's `*` loop gets from remembering one star. An exclusion or a
// negation is a SPAN: its main part is run once to collect every end it can
// reach, each end the exclusions do not also match continues the match.
//
// `(#aN)` is zsh's walk: an error is taken only where a node fails, and only the
// characters written in the pattern may be missing, wrong or swapped. The state is
// then (node, position, errors), in an instance of the walk of its own, so that a
// pattern without the flag runs the code it always did.

enum pattern_dialect : uint8_t {
	pattern_extended = 1u << 0,  // extendedglob
	pattern_ksh = 1u << 1,       // kshglob
	pattern_numeric = 1u << 2,   // `<N-M>`, which zsh has unless shglob
	// `(a|b)` with no other syntax. pattern.cpp's matcher reads a group
	// itself, but its SEARCH does not, so `${x/(b|c)/X}` asks for this: the
	// engine then searches. Unless shglob, as zsh has groups.
	pattern_groups = 1u << 3,
	// Every character folds, as after a (#i): bash's nocasematch, and
	// nocaseglob in a glob (#469).
	pattern_nocase = 1u << 4,
	// bash's extglob: a `(` without one of ksh's operators before it and a `|`
	// outside a group are ordinary characters.
	pattern_bash = 1u << 5,
	// `disable -p` has turned a character off (zsh_opt::patterns_off).
	pattern_off = 1u << 6,
};

// `pattern` with a backslash before each character that is off; `out` has room
// for twice its size. The bytes written. A `*(` or `?(` that is off alone stays
// what it is: the plain `*` cannot be told from ksh's here.
[[nodiscard]] size_t escape_disabled_patterns(std::string_view pattern, char* out) noexcept;

// What (#b) and (#m) recorded on a successful match. Byte offsets into the
// subject; a group that took no part has begin == end == npos.
struct pattern_captures {
	static constexpr unsigned kMax = 9;
	bool backrefs = false;  // the pattern has a (#b) group
	bool whole = false;     // the pattern said (#m)
	unsigned count = 0;     // groups numbered
	size_t begin[kMax] = {};
	size_t end[kMax] = {};
	size_t match_begin = 0;
	size_t match_end = 0;
	[[nodiscard]] bool wanted() const noexcept { return backrefs || whole; }
};

// True when `pattern`, read under `dialect`, uses anything the old matcher does
// not read. A single pass, and false for every pattern when dialect is zero.
[[nodiscard]] bool needs_extended(std::string_view pattern, uint8_t dialect) noexcept;

// One compiled pattern, matched against many subjects.
class extended_pattern {
public:
	// False when the pattern is malformed - zsh's "bad pattern": a misplaced
	// (#c...), an unknown flag. The pattern is then unusable.
	bool compile(std::string_view pattern, uint8_t dialect) noexcept;

	// text[from, to) entirely. `caps` may be null.
	[[nodiscard]] bool match(std::string_view text, size_t from, size_t to, bool period_is_special,
	                         pattern_captures* caps) const noexcept;
	[[nodiscard]] bool match(std::string_view text) const noexcept {
		return match(text, 0, text.size(), false, nullptr);
	}

	// Where the match starting at `from` ends, at most at `to`, or no_end. For
	// a trim and a search. The shortest is that. The long one is zsh's: the
	// FIRST the walk reaches, alternatives in order and repeats greedy, so
	// `${x##(a|ab)}` takes `a` from `ab` (#347). bash's is the longest there is.
	static constexpr size_t no_end = static_cast<size_t>(-1);
	[[nodiscard]] size_t match_end(std::string_view text, size_t from, size_t to,
	                               bool shortest) const noexcept;

	// Every start in text[from, last] at once, in one pass over the text (#503):
	// asked start by start, as match_end is, a value of n characters takes n walks.
	// A search with `from` above 0 may use what the one before found in the same text,
	// which must not have changed since; one from 0 starts anew.
	// Which match is taken:
	enum class taking : uint8_t {
		found_first,    // of the leftmost start, the end match_end takes
		longest,        // the furthest end
		shortest,       // the nearest one
		to_end,         // the leftmost start of a match that ends where the text does
		to_end_last,    // the rightmost such start
		last_start,     // the rightmost start of any match, with some end
	};
	struct span {
		size_t begin = no_end;
		size_t end = no_end;
	};
	[[nodiscard]] span search(std::string_view text, size_t from, size_t last,
	                          taking what) const noexcept;
	// Whether it can: an exclusion and an allowed error are asked of one start.
	[[nodiscard]] bool searches() const noexcept {
		return _errors == 0 && _exclusions.empty() && !_nodes.empty();
	}
	// How many characters its searches have read so far, for a test of the growth.
	[[nodiscard]] uint64_t characters_read() const noexcept { return _step; }
	// What match_end's long end is.
	[[nodiscard]] taking long_end() const noexcept {
		return _longest ? taking::longest : taking::found_first;
	}

	// Whether `text` matches after `errors` made elsewhere; adds the fewest it takes.
	[[nodiscard]] bool counts_errors(std::string_view text, uint32_t& errors) const noexcept;

	[[nodiscard]] bool wants_captures() const noexcept { return _backrefs || _whole; }
	[[nodiscard]] bool numbered_groups() const noexcept { return _groups != 0; }

	struct node {
		enum class kind : uint8_t {
			end, chr, any, bracket, star, num, split, open, close, at_start, at_end, span,
			slack  // before an end where errors are allowed: a character too many
		};
		kind what = kind::end;
		uint8_t fold = 0;   // 0 exact, 1 (#i), 2 (#l)
		uint16_t slot = 0;  // open/close: the capture slot; else the errors allowed here
		uint32_t next = 0;
		uint32_t alt = 0;   // split: the second choice; span: the main part
		char32_t value = 0; // chr
		uint32_t at = 0;    // bracket: its `[` in the pattern; num: its number
		uint64_t low = 0;   // num: the bounds; span: first exclusion, and count;
		                    // chr: whether the next node is the next character
		uint64_t high = 0;
	};
	struct ast;

private:
	struct context;
	struct approximate;
	struct sweep;
	template <bool Approximate>
	bool run(context& c, uint32_t start, size_t pos) const noexcept;
	size_t approximate_end(std::string_view text, size_t from, size_t to, bool shortest) const noexcept;
	uint32_t emit(const tl::vector<ast>& tree, uint32_t at, uint32_t next) noexcept;

	std::string_view _pattern;
	tl::vector<node> _nodes;
	tl::vector<uint32_t> _exclusions;
	uint32_t _start = 0;
	unsigned _groups = 0;
	uint32_t _numbers = 0;  // `<N-M>`s
	bool _backrefs = false;
	bool _whole = false;
	bool _longest = false;  // bash's reading: the longest end, not the first
	bool _too_big = false;
	uint8_t _errors = 0;    // the most any `(#aN)` of it allows

	// Scratch, kept between matches so a directory scan allocates once.
	mutable tl::vector<uint64_t> _visited;
	mutable tl::vector<uint64_t> _ends;
	struct choice {
		uint32_t node;
		uint32_t log;
		size_t pos;
		size_t low;  // a star's range: positions down to here, or npos
	};
	mutable tl::vector<choice> _stack;
	struct undo {
		uint32_t slot;
		size_t value;
	};
	mutable tl::vector<undo> _log;
	// The search's: the states alive before a character and after it, and when each
	// was last reached. As many as the pattern has, however long the text is.
	struct thread {
		size_t start;
		uint64_t value;   // num: of the digits read
		uint32_t node;
		uint32_t digits;  // and how many since the first that is not 0
	};
	mutable tl::vector<thread> _alive[2];
	mutable tl::vector<uint64_t> _reached;
	mutable tl::vector<uint32_t> _choices;
	mutable uint64_t _step = 0;
	// Where a state is known to lead to no match, a run of positions for each node:
	// `known` from the searches before in the same text, `now` from this one, which
	// counts while no match came after it.
	struct dead_run {
		size_t from = 0, to = 0;            // known
		size_t now_from = 0, now_to = 0;
		uint64_t since = 0;                 // the match before `now`, by its step
	};
	mutable tl::vector<dead_run> _dead;
	// The text while a run is known, by its address and its size: a state dead in a
	// part of a text may be alive in the whole.
	mutable std::string_view _dead_in;
	mutable size_t _slots[2 * pattern_captures::kMax] = {};
};

// One-shot conveniences over extended_pattern, for a caller that matches a
// pattern once. A malformed pattern matches nothing.
[[nodiscard]] bool extended_match(std::string_view pattern, uint8_t dialect, std::string_view text,
                                  bool period_is_special, pattern_captures* caps) noexcept;

// The compiled program for `pattern`, from a small cache of the patterns used
// last - a `case` in a loop and a directory scan compile once - or null when
// the pattern is malformed. Valid until the next call: hold it across nothing
// that may match another pattern.
[[nodiscard]] const extended_pattern* extended_cached(std::string_view pattern,
                                                      uint8_t dialect) noexcept;

// Shared with pattern.cpp, whose grammar this engine reuses for a bracket
// expression and a character.
namespace pattern_detail {
bool bracket(std::string_view pattern, size_t& at, char32_t c, bool& well_formed) noexcept;
char32_t read_char(std::string_view s, size_t at, size_t& length) noexcept;
bool ascii(std::string_view s) noexcept;
} // namespace pattern_detail

} // namespace lesh::runtime
