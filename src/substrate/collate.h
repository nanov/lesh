#pragma once
#include <locale.h>
#include <string.h>
#include <wchar.h>
#ifdef __APPLE__
#include <xlocale.h>  // strcoll_l
#endif
#include <string_view>

namespace lesh::collate {

// THE USER'S COLLATING SEQUENCE, AND NOTHING ELSE ABOUT THEIR LOCALE (#218).
//
// POSIX XCU says `ls` sorts "according to the collating sequence in the current
// locale", and `/bin/ls` and GNU `gls` both do. Ours did not: the builtin routed
// through `strcoll`, the shell has never called `setlocale`, and `strcoll` in the
// C locale is byte order - so a listing under `en_US.UTF-8` came back
// `Banana Cherry apple zebra Ähre éclair` where both references said
// `Ähre apple Banana Cherry éclair zebra`.
//
// THE FIX IS AN OBJECT, NOT A MODE. A shell-wide `setlocale` would move regex
// ranges, `[[:alpha:]]`, case conversion and pattern matching all at once - a
// separate, conformance-risking decision that must not happen as a side effect of
// somebody typing `ls`. A `locale_t` handed explicitly to `strcoll_l` reaches
// exactly one comparison and cannot reach anything the corpus measures.
//
// WHY THIS IS IN substrate/ AND NOT NEXT TO `ls`. Two reasons, and the second is
// the load-bearing one:
//
//   - `ls` is not the last reader. #181's `-v` version sort and its `--sort`
//     variants collate the same names, and any future sorted listing wants the
//     same answer as this one. A helper under `src/leshnici/coreutils/` would be
//     copied the day a second caller appeared, and two `newlocale` calls that
//     disagree are worse than none.
//   - THE CACHE IS PROCESS-WIDE MUTABLE STATE, which is precisely the argument
//     that made `lesh_substrate` a STATIC library rather than an INTERFACE one
//     for the logger: one translation unit has to own the word, or every linked
//     target gets its own copy and its own `newlocale`. `substrate` is the only
//     layer both a builtin and the editor already link, and it depends on nothing
//     - so putting a `locale_t` here adds no edge to the graph.
//
// THE SURFACE IS ONE FUNCTION on purpose. Everything a caller needs is the
// `locale_t`; a `compare(a, b)` wrapper would have to re-resolve the environment
// per comparison, which is a `getenv` inside an O(n log n) sort. Hoist the call
// out of the sort, hold the answer, branch on it once.
//
// THE MASK IS COLLATE **AND** CTYPE, and the second is not padding. Measured on
// macOS 25.2 (2026-08-31) against the fixture above:
// `newlocale(LC_COLLATE_MASK, "", 0)` sorted it `éclair Ähre apple Banana Cherry
// zebra` while `/bin/ls` gave `Ähre apple Banana Cherry éclair zebra`. Darwin's
// `strcoll_l` decodes a name through the locale object's LC_CTYPE before it
// consults the collation table, and an object built from LC_COLLATE alone carries
// the C locale's ctype - so every multibyte name fell back to bytes and only the
// ASCII half of the fix worked. With both masks the output is `/bin/ls`'s,
// byte for byte, which is what `setlocale(LC_ALL, "")` inside `/bin/ls` buys it.
// The wider mask costs no reach: this object is only ever handed to `strcoll_l`.
//
// THE EMPTY NAME is what makes it the USER'S locale rather than a guess. POSIX
// resolves each category from `LC_ALL`, then that category's own variable, then
// `LANG` - the same order and the same variables an external `ls` reads.
//
// **NULL IS A REAL ANSWER AND THE CALLER MUST BRANCH.** `newlocale` returns
// `(locale_t)0` for a locale the system does not have (measured:
// `LC_ALL=zz_ZZ.bogus`), and `strcoll_l` with a null locale is undefined. Fall
// back to `strcmp` - byte order, which is exactly the degradation `/bin/ls` shows
// under `LC_ALL=C` and therefore not a second behaviour to explain.
//
// CACHED, AND RE-RESOLVED WHEN THE ENVIRONMENT MOVES. The four variables above
// are the cache key; a change frees the old object and builds a new one. Reading
// four `getenv`s per `ls` invocation is free next to one `opendir`, and it is the
// only thing that keeps a long-lived interactive session honest.
//
// ONE THREAD, so the cache needs no lock: since #145 the shell is a single thread
// running cooperative stackful fibers (ADR-0011), and a fiber cannot be preempted
// between the read and the write.
//
// WHAT THIS DOES NOT SEE, written down because it will look like a bug someday:
// the PROCESS environment. `shell_state` copies `environ` into its own table at
// startup and never calls `setenv`, so `export LC_COLLATE=de_DE.UTF-8` inside a
// running session reaches an external `ls` through `environment_block()` and does
// NOT reach this. Raised on #218 rather than decided here; the reported bug is
// the locale the shell STARTED in being ignored, and that is what this fixes.
//
// `newlocale`, `strcoll_l` and `freelocale` are POSIX.1-2008 and identical on
// macOS and Linux - hence no `#ifdef` anywhere in this header or its source.
[[nodiscard]] ::locale_t locale() noexcept;

// One category (`LC_TIME_MASK`) of the locale called `name`, for zsh's
// $langinfo. No name, and one the system does not have, change nothing, as a
// setlocale that fails (#498): the answer is the last one asked for, at first
// the one the shell started in, or C.
[[nodiscard]] ::locale_t category(int mask, std::string_view name) noexcept;

// For a script run in this process: its shell starts with its own locale.
void forget_categories() noexcept;

// The locale called `name`, held until another is asked for: what the shell's
// own sorts use (#486), `${(o)...}` and `print -o`, whose name comes from the
// shell's variables, as in zsh. Null is byte order: an empty name, `C`, `POSIX`,
// `C.UTF-8`, or a name the system does not have.
[[nodiscard]] ::locale_t named(std::string_view name) noexcept;

// The locale called `name` for `=~`, as `named`: null is the C locale, but
// `C.UTF-8` is one of its own here. Another name gives another address.
[[nodiscard]] ::locale_t matching(std::string_view name) noexcept;

// The name `named` wants, by POSIX's order. `lookup(name, value)` is false for a
// variable that is not set.
template <class Lookup>
[[nodiscard]] std::string_view sorting_name(Lookup&& lookup,
                                            std::string_view category = "LC_COLLATE") {
	std::string_view value;
	for (const std::string_view name : {std::string_view{"LC_ALL"}, category, std::string_view{"LANG"}})
		if (lookup(name, value) && !value.empty())
			return value;
	return {};
}

} // namespace lesh::collate
