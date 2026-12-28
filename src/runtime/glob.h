#pragma once

#include "leshtl/arena.h"
#include "leshtl/arena_array.h"
#include "leshtl/arena_blocks.h"

#include <cstdint>
#include <string_view>

namespace lesh::runtime {

// Pathname expansion. See issue #23.
//
// Appends every matching pathname to `out`, sorted. When nothing matches, the
// word is appended UNCHANGED - the POSIX behaviour that surprises everyone, and
// the reason `ls *.nothing` reports "*.nothing: No such file" rather than
// silently doing nothing.
//
// Returns false when the word is not a pattern at all, so the caller can skip
// this entirely; that is the overwhelming majority of words. False is also the
// observable for "no directory was opened": it is decided by is_pattern before
// the walk starts, so a word this rejects has cost no syscall.
//
// TWO forms of the same field, because POSIX 2.6 hands pathname expansion and
// quote removal different text (#210). `pattern` is the field with its quoting
// still marked as backslash escapes - the only channel a matcher has for "this
// asterisk is data" - and is what the walk reads. `quote_removed` is the same
// field with those escapes already gone, and is what the word expands to when
// nothing matched, quote removal having run after the walk either way. The two
// differ only where a metacharacter arrived quoted, so a word with no quoting in
// it is its own pattern - which is what the overload below says.
// `blocks` is the CONSUMER's, not the walk's. A matched pathname is built straight
// into arena storage during the directory read, so the view in `out` outlives
// this call (#292), and past the arena's boundary that storage is a `malloc` block
// - so it is owned by whatever owns `out`, which is the only scope that knows how
// long the fields are read for (#226). The walk's own scratch - the pathnames of
// the directories it passes through - lands in the same arena and lives as long.
//
// `keep_unmatched` false appends NOTHING when nothing matched, for zsh's
// nullglob and nomatch (#338); the caller tells by the size of `out`.
//
// `flags` are zsh's options that change the walk, glob_flag below; zero is
// POSIX's walk.
enum glob_flag : uint8_t {
	glob_dots = 1u << 0,          // globdots: `*` matches a leading `.`
	glob_mark_dirs = 1u << 1,     // markdirs: a directory gets a trailing `/`
	glob_numeric_sort = 1u << 2,  // numericglobsort: digit runs sort by value
	glob_recursive = 1u << 3,     // zsh outside shglob: `**/` and `***/` recurse
	glob_star = 1u << 4,          // bash's globstar: `**/` recurses and a last `**`
	                              // is everything below, directories included
	glob_dot_dirs = 1u << 5,      // bash without globskipdots: `.*` finds `.` and `..`
	glob_plain_names = 1u << 6,   // bash's nocaseglob: a part of the path that is no
	                              // pattern keeps its case, where zsh looks for it in any
	glob_whole_sets = 1u << 7,    // zsh: a `/` in `[a/b]` is one of the set, which no
	                              // name has, where POSIX ends the component there
};

// Runs the code of a qualifier `e`, `+`, `oe` or `o+` for one pathname, with
// $REPLY the pathname. `replies` gets what the code left in `reply` or `REPLY`.
class command_runner;
enum class glob_reply : uint8_t { keep, drop, leaving };

// zsh's glob qualifiers, the `(...)` that ends a word under bareglobqual or the
// `(#q...)` under extendedglob: tests on each file, an order, a subscript and
// a chain of modifiers. parse_glob_qualifiers fills one; expand_pathnames
// applies all but the modifiers, which are the expander's.
struct glob_qualifiers {
	// One test. `kind` is the qualifier's letter; `cmp` is -1, 0 or 1 for a
	// size or time's `-`, exact or `+`; `unit` scales `value`.
	struct test {
		char kind = 0;
		bool negate = false;
		bool follow = false;  // after `-`: stat the link's target
		int8_t cmp = 0;
		uint8_t group = 0;    // `,` starts the next alternative
		int64_t unit = 1;
		int64_t value = 0;
		std::string_view code;  // e and +: what to run, f: the mode specification
	};
	static constexpr size_t kMaxTests = 16;
	static constexpr size_t kMaxSorts = 4;
	test tests[kMaxTests];
	uint8_t count = 0;
	uint8_t groups = 1;
	char sorts[kMaxSorts] = {};  // n L m a c d N, upper case for `O`
	bool descending[kMaxSorts] = {};
	bool sort_follow[kMaxSorts] = {};
	uint8_t sort_count = 0;
	std::string_view sort_code[kMaxSorts] = {};  // the code of `oe` and `o+`
	// `P:word:` before every match, in order, and `^P:word:` after it.
	std::string_view words[kMaxTests];
	bool word_after[kMaxTests] = {};
	uint8_t word_count = 0;
	bool has_code = false;
	command_runner* runner = nullptr;  // who runs the code
	mutable bool leaving = false;      // the code is leaving the shell: no answer
	bool null_glob = false;
	bool dots = false;
	bool numeric = false;
	bool subscript = false;
	int64_t first = 1;
	int64_t last = -1;
	int64_t limit = 0;          // Y: at most this many
	std::string_view modifiers; // after the first `:`, without it
};

// Where the qualifier group that ends `pattern` (the escaped form) opens, or
// npos when the word ends in none. `bare` is bareglobqual, `hash_q` extendedglob
// (for `(#q...)`) and `ksh` kshglob, under which `@(...)` and its friends are
// patterns.
[[nodiscard]] size_t find_glob_qualifiers(std::string_view pattern, bool bare, bool hash_q,
                                          bool ksh) noexcept;
// Reads the text between the parentheses. A diagnostic, with `bad` the character
// it names, for a qualifier lesh does not know; null when all is well. `blocks`
// takes the unquoted form of a word the text holds.
[[nodiscard]] const char* parse_glob_qualifiers(tl::arena_blocks& blocks, std::string_view text,
                                                glob_qualifiers& q, char& bad);

[[nodiscard]] bool expand_pathnames(tl::arena_blocks& blocks, std::string_view pattern,
                                    std::string_view quote_removed,
                                    tl::arena_array<std::string_view>& out,
                                    bool keep_unmatched = true, uint8_t flags = 0,
                                    uint8_t dialect = 0,
                                    const glob_qualifiers* qualifiers = nullptr);

// badpattern's question about a word that globbed to nothing: an unclosed `[`
// past the first byte, or a pattern the extended engine refuses.
[[nodiscard]] bool glob_pattern_bad(std::string_view pattern, uint8_t dialect) noexcept;
// The same about one that found something.
[[nodiscard]] bool glob_refuses(std::string_view pattern, uint8_t dialect) noexcept;

[[nodiscard]] inline bool expand_pathnames(tl::arena_blocks& blocks, std::string_view word,
                                           tl::arena_array<std::string_view>& out) {
	return expand_pathnames(blocks, word, word, out);
}

} // namespace lesh::runtime
