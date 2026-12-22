#pragma once

// `z` (#251): zoxide's jump, built in. An extension builtin, so it exists where
// the coreutils clones do - an interactive shell, or a script that said
// `set -o leshnici` - and it reaches the visited-directory store through
// `shell_state::directories()`, which only an interactive session installs.
//
//   z                  cd to $HOME
//   z -                cd to $OLDPWD
//   z DIR              cd to DIR when it is a directory (zoxide's `cd -- "$1"`)
//   z -- DIR           cd to DIR
//   z WORD...          cd to the best-ranked directory matching every word, by
//                      zoxide's rules, other than the current one
//   z -l [WORD...]     list the matches with their scores (`zoxide query -ls`)
//
// WITHOUT A STORE (a script with `set -o leshnici`): the forms that are a plain
// `cd` work, and a query or a list says "no directory store in this shell" and
// answers 1 - there is nothing ranked to ask, and a script that wants a
// directory names it.

#include "runtime/builtins.h"
#include "runtime/shell_state.h"

namespace lesh::leshnici {

[[nodiscard]] runtime::builtin_result builtin_z(runtime::shell_state& state, const runtime::builtin_context& ctx,
                                                 char** argv);
// `help z`.
void usage_z(const args::sink& out);

// `zi` (#251): zoxide's interactive jump. `zi [WORD...]` opens the editor's
// picker - the list Ctrl-R draws - over the visited directories, best first,
// with WORD... as the initial query, matched by `z`'s keyword rule. Enter (or
// Tab) cds to the selected directory and answers cd's status; Esc, Ctrl-G or
// Ctrl-C answer 1 and leave the directory as it was. Without a store, or with
// no terminal to draw on - a script, a `$( )`, a pipeline stage - it says so
// and answers 1.
[[nodiscard]] runtime::builtin_result builtin_zi(runtime::shell_state& state, const runtime::builtin_context& ctx,
                                                  char** argv);
void usage_zi(const args::sink& out);

} // namespace lesh::leshnici
