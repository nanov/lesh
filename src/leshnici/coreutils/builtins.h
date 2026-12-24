#pragma once

// LESHNICI'S COREUTILS BUILTINS (#165).
//
// `ls`, `cat`, `head`, `tail` and `grep` (#436): the functions the shipped
// extension set's builtin table wires together. `leshnici.h` is the visible list and
// `install_builtins` the one verb that installs them - `src/main.cpp` includes
// that header, not this one - so nothing outside `coreutils/` needs to know
// that `ls` runs in-process, and nothing below leshnici can find out.
//
// WHY THESE EXIST AT ALL. A shell that draws its own prompt and edits its own
// line still forks `/bin/ls` to answer "what is in this directory", which costs a
// process and a `PATH` walk for a `getdents` and a `write`. The runtime cannot
// hold them - `kBuiltinRegistry` is POSIX's list and #35's `static_assert` is
// what makes it trustworthy - so they arrive through the extension table
// `runtime/builtins.h` declares, borrowed and gated.
//
// WHY IT IS A CALL AND NOT A TABLE ANYONE CAN REACH. Same answer as the prompt
// modules': a shell built by a test, a tool, or `lesh_tests` has the core set and
// only the core set, and which one you have is a fact about the call site rather
// than about the type. A shell that HAS the table still looks at it only under
// `set -o leshnici` - on by default when interactive, off in every script - so
// the POSIX command search a script sees is the one it saw before this file
// existed.
//
// OF THE FIRST FOUR, `ls`, `cat`, `head` AND `tail`, each has outgrown #165's
// deliberately small first shape. `ls` is POSIX XCU whole (#180) - the option
// set is written out on its declaration below. `head` and `tail` are XCU's `-c`
// and `-n`, the counts `tail` may spell `+N` (#177). `cat` is coreutils' whole
// set, `-A -b -e -E -n -s -t -T -u -v` (#182), because those ten are what people
// type and a subset would be a second thing to remember. Anything wider is a
// later ticket rather than a guess made here, and for `ls` those tickets are
// named: #181 is the GNU long-option layer - `-G` landed with its colour
// ticket (#224), build-flavoured because GNU and BSD disagree about the
// letter - and #183 is lsd's.

#include "leshnici/coreutils/flavor.h"
#include "runtime/builtins.h"
#include "leshtl/small_string.h"
#include "runtime/shell_state.h"

#include <span>
#include <string_view>

namespace lesh::leshnici::coreutils {

// `ls [-1AaCcdFfgHiklLmnopqRrSstux] [file...]`. Operands are paths and default
// to `.`. POSIX XCU's whole option set: the five formats (`-1 -C -x -m -l`, with
// `-n -g -o` as the long form minus a column), the selection (`-a -A -d -R`, and
// `-L`/`-H` for what a symlink means), the order (name by the environment's
// collating sequence, `-t -S -f -r`, keyed by `-c`/`-u`) and the decorations
// (`-p -F -i -s -k -q`). The order is `strcoll_l` on a `locale_t` the substrate
// resolves from `LC_ALL`/`LC_COLLATE`/`LC_CTYPE`/`LANG` (#218), which is what
// `/bin/ls` sorts by; the shell itself still never calls `setlocale`.
[[nodiscard]] runtime::builtin_result builtin_ls(runtime::shell_state& state,
                                                   const runtime::builtin_context& ctx,
                                                   char** argv);
// `help ls`: `args::write_usage` over the table above, beside it in ls.cpp.
void usage_ls(const args::sink& out);

// THE `-G` FLAVOUR PROBE (#224), for the tests and only for them: `ls`'s spec
// table is `make_ls_spec<F>()` inside ls.cpp, and flavor.h's rule is that BOTH
// flavours compile and are ASSERTED in one test binary - so ls.cpp instantiates
// this for gnu and bsd alike, each parsing the caller's argv with the REAL
// table of its flavour. `no_group` is what gnu's `-G` writes, `color_auto` is
// what bsd's writes (`--color=auto`'s store), and `usage` is `args::write_usage`
// over the table, whose `-G` line names the flavour it was built with.
struct ls_flavor_probe {
	bool ok = false;
	bool no_group = false;
	bool color_auto = false;
	tl::small_string usage;
};

template <g_flavor F>
[[nodiscard]] ls_flavor_probe probe_ls_g(char** argv);

extern template ls_flavor_probe probe_ls_g<g_flavor::gnu>(char** argv);
extern template ls_flavor_probe probe_ls_g<g_flavor::bsd>(char** argv);

// `cat [-AbeEnstTuv] [file...]`. coreutils' ten letters (#182); `-` is standard
// input, and so is no operand. With none of them the bytes are copied whole,
// which is the path a large file still takes.
[[nodiscard]] runtime::builtin_result builtin_cat(runtime::shell_state& state,
                                                   const runtime::builtin_context& ctx,
                                                   char** argv);
// `help cat`: `args::write_usage` over the table above, beside it in cat.cpp.
void usage_cat(const args::sink& out);

// `head [-c count] [-n count] [file...]`. Ten lines by default, and the last of
// `-c`/`-n` says which unit the count is in; a `==> name <==` header before each
// file when there is more than one operand, which is what POSIX specifies and
// what `tail` below does too.
[[nodiscard]] runtime::builtin_result builtin_head(runtime::shell_state& state,
                                                   const runtime::builtin_context& ctx,
                                                   char** argv);
// `help head`: `args::write_usage` over the table above, beside it in head.cpp.
void usage_head(const args::sink& out);

// `tail [-c count] [-n count] [file...]`. The last ten lines by default; a count
// spelled `+count` measures from the START instead - line or byte `count` to the
// end of the input.
[[nodiscard]] runtime::builtin_result builtin_tail(runtime::shell_state& state,
                                                   const runtime::builtin_context& ctx,
                                                   char** argv);
// `help tail`: `args::write_usage` over the table above, beside it in tail.cpp.
void usage_tail(const args::sink& out);

// `grep [-EFGacHhiLlnoqsvwx] [-A num] [-B num] [-C num] [-m num] [-e pattern]
// [-f file] [pattern] [file...]` (#436): the grep PATH leads to, macOS's or GNU
// 3.12, answered in the shell where the answer is the same. Everything else is
// `grep_declines`' to send to that binary. The matcher is `grep/regex.h`.
[[nodiscard]] runtime::builtin_result builtin_grep(runtime::shell_state& state,
                                                   const runtime::builtin_context& ctx,
                                                   char** argv);
void usage_grep(const args::sink& out);
// `extension_builtin::waits` (#275). An option error waits for nothing.
[[nodiscard]] runtime::waits_for operands_wait(char** operands) noexcept;
[[nodiscard]] runtime::waits_for cat_waits(char** argv);
[[nodiscard]] runtime::waits_for head_waits(char** argv);
[[nodiscard]] runtime::waits_for tail_waits(char** argv);
[[nodiscard]] bool grep_declines(const runtime::shell_state& state, char** argv,
                                 std::span<const std::string_view> assignments);

} // namespace lesh::leshnici::coreutils
