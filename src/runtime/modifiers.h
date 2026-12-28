#pragma once

#include "leshtl/arena_array.h"
#include "leshtl/string.h"

#include <cstdint>
#include <string_view>

// zsh's history-style modifiers on a parameter's value: `${x:h}`, `$x:t`,
// `${a:gs/l/r/}` (#372). The string transforms, with nothing of the expander in
// them: which modifiers a chain holds, how its operands expand and where its
// result goes are the expander's (expander_modifiers.cpp); what each letter
// does to one string is here, and each answers zsh 5.9's subst.c - the
// function named beside it - case for case.
//
// The path transforms return a VIEW of their input, or a static string, and
// copy nothing: `:h`, `:t`, `:r` and `:e` only ever shorten a value. The rest
// append to `out`.
namespace lesh::runtime::modifier {

// `:h`, and `:hN` keeping the first N components (remtpath). Trailing
// slashes are ignored, a run of slashes is one, and the root is never taken
// off: `/` stays `/`, a bare name is `.`. N past the components is the whole
// path, and N == 0 is `:h`.
[[nodiscard]] std::string_view head(std::string_view path, int64_t count) noexcept;
// `:t`, and `:tN` keeping the last N (remlpath). Trailing slashes are removed
// first, so `a/b//` is `b` and `/` is empty.
[[nodiscard]] std::string_view tail(std::string_view path, int64_t count) noexcept;
// `:r`: the path without its last component's extension (remtext).
[[nodiscard]] std::string_view root(std::string_view path) noexcept;
// `:e`: the last component's extension, empty when it has none (rembutext).
[[nodiscard]] std::string_view extension(std::string_view path) noexcept;

// `:u` and `:l`: every character by Unicode's simple case mapping
// (substrate/unicode_ctype.h), whatever the locale; `ß` stays `ß`.
void change_case(std::string_view text, bool upper, tl::arena_array<char>& out) noexcept;
// `:q`: quoted with backslashes so the shell reads it back as itself, and a
// byte that is not printable as `$'\NNN'` (quotestring's QT_BACKSLASH).
void quote(std::string_view text, tl::arena_array<char>& out) noexcept;
// bash's `$'...'` for a value that holds a byte that does not print, for `@Q`
// and `declare -p` (#469). False, and `out` untouched, when every byte prints.
[[nodiscard]] bool append_ansi_c_quoted(std::string_view text, tl::string& out);
// `:Q`: one level of quoting removed - backslashes, '...', "..." and $'...'.
void unquote(std::string_view text, tl::arena_array<char>& out) noexcept;
// `:a`: `path` made absolute against `pwd`, and `.` and `..` resolved without
// looking at the file system.
void absolute(std::string_view path, std::string_view pwd, tl::arena_array<char>& out) noexcept;
// `:A` and `:P` after the caller made `path` absolute: the symbolic links
// resolved by realpath(3). A tail that does not exist is kept as written
// after the longest prefix that does, as zsh's chrealpath keeps it.
void resolve_links(std::string_view path, tl::arena_array<char>& out) noexcept;
// The same in its two parts: the longest prefix that exists, resolved into
// `resolved`, which has room for PATH_MAX, and what is left of `path` as written.
// `done` is empty when nothing of it exists.
struct resolved_path {
	std::string_view done;
	std::string_view rest;
};
[[nodiscard]] resolved_path resolve_prefix(std::string_view path, char* resolved) noexcept;

// `:s/left/right/` and `:gs`: `left` is a literal string, never a pattern.
// `right` is the replacement as the expander prepared it: a backslash makes
// the next byte literal, and an unescaped `&` stands for `left`. False when
// `left` does not occur, and `out` is then untouched.
bool substitute(std::string_view value, std::string_view left, std::string_view right,
                bool global, tl::arena_array<char>& out) noexcept;

} // namespace lesh::runtime::modifier
