#pragma once

// WHAT LESH SAYS ABOUT GIT'S OPTIONS (#464), as one text that `git_completion`
// reads a section of when a subcommand is first completed. One text and not a
// table of rows: it has no pointer in it, so it costs the release binary its own
// bytes and a start nothing.
//
// A SECTION begins with `=NAME`, the subcommand; `=` alone is git itself. A
// name with a dot is a part for others to include. Then a line each:
//
//   -m --message=MSG|the commit message     an option: spellings, value, words
//   +push|put the changes aside             a subcommand; the lines after it,
//                                           up to the next `+`, are its own
//   @REMOTE LOCAL                           the operands, the last for the rest
//   &pathspec                               the lines of the part `=.pathspec`
//   ^--with --without                       options never to offer
//   ?                                       git's helper lists only some of
//                                           this subcommand's options
//
// A VALUE is `=VALUE`, or `[=VALUE]` when only `--name=value` gives it one. With
// a comma it is the words to choose from; FILE, DIR, REF, BRANCH, LOCAL, TAG and
// REMOTE are listed from the place they name, joined by `+`; `-` is nothing; any
// other word only names the value.
//
// BEFORE THE SPELLINGS: `*` may be given again, `~` is offered once `--no` was
// typed, `?` is not in the helper's list though git takes it.

#include <string_view>

namespace lesh::ui {

[[nodiscard]] std::string_view git_option_table() noexcept;

} // namespace lesh::ui
