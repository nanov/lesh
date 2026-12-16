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

[[nodiscard]] runtime::builtin_result builtin_z(runtime::shell_state& state, char** argv);
// `help z`.
void usage_z(const args::sink& out);

} // namespace lesh::leshnici
