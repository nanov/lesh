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
};
[[nodiscard]] bool expand_pathnames(tl::arena_blocks& blocks, std::string_view pattern,
                                    std::string_view quote_removed,
                                    tl::arena_array<std::string_view>& out,
                                    bool keep_unmatched = true, uint8_t flags = 0);

[[nodiscard]] inline bool expand_pathnames(tl::arena_blocks& blocks, std::string_view word,
                                           tl::arena_array<std::string_view>& out) {
	return expand_pathnames(blocks, word, word, out);
}

} // namespace lesh::runtime
