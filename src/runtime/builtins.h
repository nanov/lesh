#pragma once
#include "substrate/args.h"
#include "leshtl/heap.h"
#include "substrate/numeric.h"

#include "runtime/shell_state.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include "leshtl/function_ref.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include <span>
#include <string_view>
#include <sys/stat.h>
#include <utility>

namespace lesh::runtime {

struct style_values;

// The POSIX builtin set. See issue #24.
//
// A builtin runs in THIS process, which is the whole point: `cd` in a forked
// child would change the child's directory and then exit, achieving nothing.
// That is why dispatch happens before the fork rather than after.

// How a builtin finished, and what the shell should do about it.
//
// Exit status alone is not enough: `exit`, `return`, `break` and `continue` all
// need to unwind the executor rather than merely report a number, and POSIX makes
// a failing SPECIAL builtin fatal to a non-interactive shell while the same
// failure in a regular one is not. Encoding that in the return type means the
// caller cannot forget it.
enum class control_flow {
	normal,        // carry on
	exit_shell,    // `exit`, or a special builtin that failed
	return_from,   // `return` - needs functions (#25)
	break_loop,    // `break` - needs loops (#19)
	continue_loop, // `continue` - needs loops (#19)
	// SIGINT caught by an interactive shell's default action (#52). Not something a
	// builtin can produce - it arrives asynchronously - but it unwinds exactly the
	// way `break` and `return` do, so every construct that already lets those out
	// lets this out, and none of them had to learn a second mechanism.
	interrupted,
	// A READER THAT A CTRL-Z MADE A JOB (#484): the shell enters it as one it was
	// waiting for. Only from a call the executor offered that to.
	went_to_a_job,
};

// WHICH INPUT A COMMAND LOOP IS READING (#74).
//
// The shell reads commands in three situations - its own input; a nested source
// an `eval`, a `.`, a trap body or a command substitution handed it; and the body
// of a compound command - and the loop is the SAME loop for all three
// (`run_command_list`, reached from `run_parsed` and `run_compound_list`). Every
// guard it applies is shared: the syntax-error exit, `set -n`, pending traps, the
// interrupt unwind, `set -e`.
//
// One rule is not, and this enum exists to carry exactly that one. A `return`,
// `break` or `continue` that escapes every construct around it ENDS the shell's
// own input - dash and zsh both stop there - whereas out of an `eval` it must
// TRAVEL, because `eval return` inside a function returns from the function
// (return-p.tst's 'returning out of eval'). One flag, named, beats two loops that
// drift: the copy this replaced went without `run_pending_traps` for its whole
// life, and the moment #67 routed a command substitution through it that cost
// fifteen signal files three assertions each.
enum class source_kind : uint8_t {
	shell_input, // the shell's own input: an escaping unwind ends it
	nested,      // an `eval` operand, a dot script, a trap body, a substituted body
};

// WHICH OF POSIX XCU 2.8.1'S ERROR CLASSES A NON-ZERO STATUS BELONGS TO (#66).
//
// That table is what makes a special builtin's failure fatal to a non-interactive
// shell, and the rows it lists are closed: a shell language syntax error, an
// expansion error, a redirection error, a variable assignment error, and a
// UTILITY SYNTAX ERROR - which the table itself parenthesises as "option or
// operand error", meaning the command line was not the shape the utility accepts.
// A command line that WAS the right shape, whose operation then failed, is on none
// of those rows.
//
// The distinction had no representation here, so try_run_builtin applied the rule
// to any non-zero status at all and `trap "" "" || echo reached` killed the script
// at a line whose author had written down that the failure was expected. dash,
// bash, zsh and yash all draw the line; lesh collapsed it.
//
// `usage` IS THE DEFAULT, and deliberately so. Nearly every failure a special
// builtin can report is a malformed command line, that is the answer #34 built
// error-p.tst's 220 assertions on, and a new builtin that says nothing therefore
// keeps the answer this shell already gives. The exceptions name themselves, which
// is the direction that fails safe: forgetting the marker leaves a shell that
// exits too eagerly, where the inverted default would leave one that runs on past
// an error POSIX requires it to die on.
enum class failure_kind {
	usage,        // the command line was wrong: fatal in a special builtin
	operational,  // the command line was right and the operation failed: never fatal
	// zsh's error abort (#285): a readonly write refused under errorabort (#329).
	// try_run_builtin sets it with `control_flow::exit_shell`, and the executor
	// unwinds to the nearest `eval`, dot script or subshell rather than exiting.
	aborts,
	// bash's builtin handed too many operands (#469), with
	// `control_flow::exit_shell`: back to the top, out of every function, loop,
	// `eval` and dot script, where a script reads on with status 2. A subshell
	// and `bash -c` end.
	discards,
};

struct builtin_result {
	int status = 0;
	control_flow flow = control_flow::normal;
	int level = 1;  // for break/continue N
	failure_kind failure = failure_kind::usage;
};

// One byte of input for `read` and `select`, and never more. See the definition.
// `trapped`: a trapped signal ended the wait, and what was read counts; `left`:
// a trap's `exit` or `return` did, and the status is the shell's last.
enum class byte_read { byte, end, interrupted, trapped, left };
[[nodiscard]] byte_read read_byte(shell_state& state, int fd, char& c);
// One read(2) of up to `size` bytes, a signal answered as read_byte does it.
// `got` is what it returned.
[[nodiscard]] byte_read read_some(shell_state& state, int fd, char* into, size_t size, ssize_t& got);
// Whether `fd` is a terminal, for the last stage at a prompt (#523): of standard
// input asked once for as long as it stays where it is.
[[nodiscard]] bool stage_fd_is_terminal(const shell_state& state, int fd) noexcept;
// While the shell reads the terminal itself in the last stage of a pipeline at a
// prompt (#523): the stages before it have the terminal, and a read of a shell in
// the background fails. One load anywhere else.
class stage_terminal {
public:
	stage_terminal(shell_state& state, int fd) noexcept : _state(state) {
		if (g_stage_watch != 0) [[unlikely]]
			_on = stage_fd_is_terminal(state, fd) && state.take_stage_terminal();
	}
	~stage_terminal() {
		if (_on) [[unlikely]]
			_state.give_stage_terminal_back();
	}
	stage_terminal(const stage_terminal&) = delete;
	stage_terminal& operator=(const stage_terminal&) = delete;

private:
	shell_state& _state;
	bool _on = false;
};
// For the person at the terminal, wherever standard error goes.
void write_to_terminal(const shell_state& state, std::string_view text);
// zsh's question before `rm *` at a prompt; `directory` is what stands before the
// `/*`, empty for a lone `*`.
enum class rm_answer : uint8_t { yes, no, interrupted };
[[nodiscard]] rm_answer ask_rm_star(shell_state& state, std::string_view directory);
// `read -t`: `byte` when `fd` has something to say in time, else `end`.
[[nodiscard]] byte_read readable_within(shell_state& state, int fd, double seconds);
// bash's `mapfile` and `readarray` (#469). `run` runs a callback's text.
[[nodiscard]] int run_mapfile(shell_state& state, char** argv,
                              int (*run)(void*, std::string_view), void* ctx);
// bash's operand that names what to assign, of `read` and `printf -v`: a name,
// or `a[3]` and `h[key]` with the subscript as the shell expanded it. The
// builtin's status, 0 or 1 with the refusal reported.
[[nodiscard]] int assign_reference(shell_state& state, std::string_view who,
                                   std::string_view target, std::string_view value);

// zsh's words and status for a call with the wrong number of operands: 1, and
// never the end of a script. `low` and `high` bound the operands from
// `operands`; false when they fit, or when the shell is not like zsh.
[[nodiscard]] bool zsh_refuses_count(const shell_state& state, std::string_view who,
                                     char* const* operands, size_t low, size_t high);
inline constexpr builtin_result kZshRefused{1, control_flow::normal, 1, failure_kind::operational};

// An operand that is no name: zsh's error abort with zsh's words, or `{2}` with
// dash's.
[[nodiscard]] builtin_result refuse_name(const shell_state& state, std::string_view who,
                                         std::string_view name);

// Where a builtin's implementation lives.
//
// Not a detail: a name the shell CLASSIFIES as a builtin is never looked up on
// PATH, so a classified name with no implementation anywhere is a command that
// cannot run and does not say so. Recording the answer in the registry is what
// lets the compiler check it.
enum class builtin_home {
	table,     // the handler table in builtins.cpp
	executor,  // runtime/executor.cpp - needs the front end, the process, or jobs
};

// What `command -v` writes for a builtin: its own name, or the pathname the
// search would find for it.
//
// POSIX XCU `command` requires a bare name for the built-ins that must BE built
// in - a special builtin, and the ones whose whole purpose is to touch the
// shell's own state - and an absolute pathname for a REGULAR built-in utility,
// which is a utility the shell could equally have found on PATH and chose to
// implement itself. So `command -v echo` writes /bin/echo and `command -v read`
// writes read.
//
// A field rather than something derived from `kind`: kind decides the two things
// POSIX attaches to a SPECIAL builtin (a failure exits the shell, assignments
// persist), and every name here that is not special shares that answer while
// splitting two ways on this one.
//
// dash writes the bare name for both and fails command-p.tst's 'output of
// describing non-special built-in (-v)' for it. The divergence is recorded in
// tests/spec/posix_gaps.spec rather than chosen quietly.
enum class builtin_report {
	name,      // written as itself: a special or must-be-built-in utility
	pathname,  // written as the absolute pathname the search finds
};

// WHAT `help NAME` WRITES (#148) comes from one of two places, and the
// registry's `static_assert` in builtins.cpp checks every name has exactly one.
// A builtin that parses through `lesh::args` is described by its own spec - the
// handler table carries the rows and `args::write_usage` formats them, so the
// usage cannot drift from the parse. One that #155 ruled outside the parser (the
// operand-only utilities `first_operand` reads, `echo`, `command`'s precedence
// loop, `test`'s expression grammar) has no rows to format, so its row here
// carries a one-line `synopsis` instead, written after `usage: ` as it stands.
// WHETHER A BUILTIN CAN PUT BYTES IN stdout's BUFFER (#324). The executor
// flushes stdout and stderr around a builtin, clears stdout's error flag before
// it and reads that flag after it, because a builtin writes through stdio and
// its bytes must reach the fd its redirections set up, in order. A builtin that
// never writes standard output has no bytes to place: when it also has no
// redirection there is nothing for the flush, the clear or the check to do -
// and on macOS they were ~18% of a `while [ ]; do :; done` iteration.
//
// `silent` is a promise about STANDARD OUTPUT ONLY. A diagnostic goes to
// stderr, which stdio leaves unbuffered, so it reaches the fd as it is written;
// and stdout's buffer is already empty then, because every builtin that can fill
// it is flushed after it runs. So a silent builtin's error still lands after the
// output that came before it. A builtin that writes a listing for SOME operands
// (`typeset` with none, `export -p`) is `writes`: the answer is per name, not
// per call - except for `declares` (#326), whose answer the operands give.
enum class builtin_output {
	writes,  // may write standard output: flushed and checked after every call
	silent,  // never writes standard output
	// `local`, `typeset`, `declare`, `integer`: silent when every operand is a
	// NAME=value and none is an option word - `local x=1`, the declaration in a
	// function body - and `writes` otherwise, because a bare name that is already
	// set is listed, and so is everything under `-p` or with no operand at all.
	declares,
};

// Whether this call of a builtin may write standard output: `output` itself,
// with `declares` read off the operands (#326). An extended operand - `local
// f=(a b)` - reaches argv as its bare name and so counts as writing, which
// costs a flush and loses nothing.
[[nodiscard]] constexpr bool may_write_output(builtin_output output,
                                              char* const* argv) noexcept {
	if (output != builtin_output::declares)
		return output == builtin_output::writes;
	if (argv[1] == nullptr)
		return true;
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word.empty() || word[0] == '-' || word[0] == '+' ||
		    word.find('=') == std::string_view::npos)
			return true;
	}
	return false;
}

struct builtin_descriptor {
	std::string_view name;
	builtin_kind kind;
	builtin_home home;
	builtin_report report = builtin_report::name;
	std::string_view synopsis = {};
	builtin_output output = builtin_output::writes;
};

// THE registry: every name POSIX gives this shell as a builtin, its kind, and
// where it is implemented. `classify_builtin` reads this, and builtins.cpp
// static_asserts the handler table against it, so a name cannot be classified
// without an implementation.
//
// This existed as two lists in shell_state.cpp with no relation to the handler
// table, and they disagreed: `test` and `readonly` were classified with no
// handler, which made the search order stop before PATH and left
// `test 1 = 2; echo $?` reporting 0 (#35).
//
// `[` is here with `test` and runs the same handler. POSIX lists it as a utility
// of its own with the same operators, dash and every other shell make it a
// builtin, and leaving it out meant `[ 1 = 2 ]` forked /bin/[ - which answered
// correctly and hid the fact that `test` did not.
//
// `getopts` is regular and not special: POSIX 2.14 lists it nowhere in the
// special set, so its failure must not exit a non-interactive shell - `getopts`
// with too few operands has to report and carry on, the way dash does.
inline constexpr std::array<builtin_descriptor, 117> kBuiltinTable = {{
	// POSIX XCU 2.14, the special builtins. The list is closed and the membership
	// matters: a failure in one of these exits a non-interactive shell, and
	// assignments preceding one persist.
	{"break", builtin_kind::special, builtin_home::table, builtin_report::name,
	 "break [n]", builtin_output::silent},
	{":", builtin_kind::special, builtin_home::table, builtin_report::name,
	 ": [argument...]", builtin_output::silent},
	{"continue", builtin_kind::special, builtin_home::table, builtin_report::name,
	 "continue [n]", builtin_output::silent},
	{".", builtin_kind::special, builtin_home::executor, builtin_report::name,
	 ". file"},
	{"eval", builtin_kind::special, builtin_home::executor, builtin_report::name,
	 "eval [argument...]"},
	{"exec", builtin_kind::special, builtin_home::executor, builtin_report::name,
	 "exec [command [argument...]]"},
	{"exit", builtin_kind::special, builtin_home::table, builtin_report::name,
	 "exit [n]"},
	{"export", builtin_kind::special, builtin_home::table},
	{"readonly", builtin_kind::special, builtin_home::table},
	{"return", builtin_kind::special, builtin_home::table, builtin_report::name,
	 "return [n]", builtin_output::silent},
	{"set", builtin_kind::special, builtin_home::table},
	{"shift", builtin_kind::special, builtin_home::table, builtin_report::name,
	 "shift [n]", builtin_output::silent},
	{"times", builtin_kind::special, builtin_home::table, builtin_report::name,
	 "times"},
	{"trap", builtin_kind::special, builtin_home::table},
	// `unset` is here for BOTH forms. The `-f` form used to be intercepted by the
	// executor, because the function table was the executor's; #106 moved it to
	// shell state, which is what try_run_builtin is handed.
	{"unset", builtin_kind::special, builtin_home::table},
	// The regular builtins lesh implements. `builtin_report` splits them: the ones
	// that exist only to change the shell it runs in are reported by name, and the
	// ones that are also utilities on PATH are reported by pathname. `alias`,
	// `cd`, `command`, `getopts`, `read`, `unalias` and `wait` are in the first
	// group because none of them could do its job in a separate process at all.
	{"alias", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "alias [name[=value]...]"},
	// `bind` is the rc surface for the keymap registry (#117). Reported by name
	// and never by pathname: there is no `/usr/bin/bind` it could stand in for,
	// and its whole purpose is to change the shell it runs in.
	{"bind", builtin_kind::regular, builtin_home::table},
	// zsh's spellings of the same surface (#369), by name for `bind`'s reason.
	{"bindkey", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "bindkey [-evaRp] [-M keymap] [-lLrsAN] [key [widget]]..."},
	{"vared", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "vared [-Aacghe] [-p prompt] [-r rprompt] [-M keymap] [-m keymap] name"},
	{"zle", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zle -N widget [function] | -A old new | -l [-L] | -D widget... | -F [-Lw] [fd [handler]] | "
	 "-R [-c] [text [string]...] | -M text | -U string | -K keymap | -I | "
	 "widget [-n num] [-Nw] [arg]..."},
	{"cd", builtin_kind::regular, builtin_home::table},
	// zsh's directory stack (#347), reported by name for `cd`'s reason: each
	// exists to move the shell it runs in.
	{"dirs", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "dirs [-clpv] [dir...]"},
	{"popd", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "popd [+N|-N]"},
	{"pushd", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "pushd [dir|+N|-N]"},
	// `command` is the executor's: the RUNNING form has to bypass function lookup
	// on its way to a command the executor alone knows how to run, and the
	// DESCRIBING form needs the reserved words the parser holds.
	{"command", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "command [-p] [-v|-V] command_name [argument...]"},
	{"echo", builtin_kind::regular, builtin_home::table, builtin_report::pathname,
	 "echo [string...]"},
	// `fc` re-runs history, so it is the executor's for `eval`'s reason: running a
	// command line re-enters the front end. Its listing and its history reads are
	// `run_fc` in builtins_utility.cpp, handed a runner (#274).
	{"fc", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "fc [-e ename] [-lnr] [first [last]] | fc -s [old=new] [command]"},
	{"false", builtin_kind::regular, builtin_home::table, builtin_report::pathname,
	 "false", builtin_output::silent},
	// `help` is lesh's own, like `bind`: there is no POSIX `help`, and bash's is
	// the model (#148). Regular, so `help nosuch` reports and carries on, and
	// described by its synopsis because its spec has no rows to format.
	// `hash` (#254) and the four below it (#274) are reported by NAME although
	// macOS ships a `/usr/bin/` wrapper for each: every one of them exists to
	// read or change THIS shell - its hash table, its aliases and functions, its
	// file mode creation mask, its resource limits - and a wrapper in a child
	// does nothing, which is the defect #274 was opened for.
	{"hash", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "hash [-lr] [-p pathname] [-dt] [name...] | hash -d[Lmrv] [name[=dir]...]"},
	{"help", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "help [name...]"},
	{"getopts", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "getopts optstring name [parameter...]"},
	{"kill", builtin_kind::regular, builtin_home::table, builtin_report::pathname},
	// `leshper` is the editor's door from shell code (#186, owner decision Q2):
	// `leshper VERB` runs one of the editor's actions from inside a function a
	// key is bound to with `bind -x`. Reported by name for `bind`'s reason, and
	// described by its synopsis because its verbs are operands, not options.
	{"leshper", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "leshper accept-line|convert [file] [--stdout] [-o dir]|plugins [pack]|prompt [theme]|reset-prompt|import atuin|zoxide [path]|lua check [file]|lua reload|lua types [--luarc]"},
	// `print` (#294) is zsh's, and every zsh test corpus writes with it. Reported
	// by name: there is no `/usr/bin/print` it could stand in for. A new name, so
	// no sh script can have meant anything else by it.
	{"print", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "print [-lnNr] [--] [argument...]"},
	// `printf` (#299) is a utility on PATH that every shell builds in so a call
	// costs no fork; reported by pathname for `echo`'s reason.
	{"printf", builtin_kind::regular, builtin_home::table, builtin_report::pathname,
	 "printf [-v var] format [argument...]"},
	{"pwd", builtin_kind::regular, builtin_home::table, builtin_report::pathname},
	// `prompt` is `bind` one console over (#157): the rc surface for the prompt
	// engine, where `bind` is the rc surface for the keymap registry. Reported by
	// name on the same argument, and it is the same argument: there is no
	// `/usr/bin/prompt` it could stand in for, and its whole purpose is to change
	// the shell it runs in - a prompt set in a subprocess would die with it.
	{"prompt", builtin_kind::regular, builtin_home::table},
	{"read", builtin_kind::regular, builtin_home::table},
	{"test", builtin_kind::regular, builtin_home::table, builtin_report::pathname,
	 "test [expression]", builtin_output::silent},
	{"[", builtin_kind::regular, builtin_home::table, builtin_report::pathname,
	 "[ [expression] ]", builtin_output::silent},
	{"true", builtin_kind::regular, builtin_home::table, builtin_report::pathname,
	 "true", builtin_output::silent},
	{"type", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "type [-afptP] name..."},
	{"ulimit", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "ulimit [-SHa] [-cdeflmnpqrstuvx] [limit]"},
	{"umask", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "umask [-p] [-S] [mode]"},
	{"unalias", builtin_kind::regular, builtin_home::table},
	// zsh's and bash's `builtin name args`: the executor strips it when `name`
	// is a builtin, so the handler is reached only to refuse a name that is not.
	{"builtin", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "builtin name [arg...]"},
	// zsh's declaration builtins and option switches (#285), reported by name
	// for `print`'s reason: each exists to change the shell it runs in, and no
	// sh script can have meant anything else by these names. Regular, as in
	// zsh: a bad operand reports and the script carries on.
	{"declare", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "declare [-aiglLmpRrUuxZ] [+gilLmRrUuxZ] [name[=value]...]",
	 builtin_output::declares},
	// `emulate` (#286) is the executor's for `fc`'s reason: `-c` runs a
	// command line. Its option work is `run_emulate` in builtin_typeset.cpp.
	// `autoload` (#347) is the executor's for `eval`'s reason: loading a
	// function is parsing and running its file.
	{"autoload", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "autoload [-UzktTdw] [+X] name..."},
	// zsh's `functions` (printing a function back as text, its flags, `-c`),
	// the executor's for `autoload`'s reason; `whence` and `which` describe a
	// name as zsh does. Each by name: no `/usr/bin/` wrapper could see this
	// shell's functions. (`/usr/bin/which` exists and is shadowed on purpose,
	// as zsh shadows it.)
	{"functions", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "functions [{+|-}tTuUkzm] [-x num] [name...] | functions -c old new"
	 " | functions {+|-}M[sm] [name [min [max [function]]]]"},
	{"whence", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "whence [-vcwfpamsS] [-x num] name..."},
	{"which", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "which [-apmsS] [-x num] name..."},
	{"where", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "where [-pmsS] [-x num] name..."},
	{"emulate", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "emulate [-lLR] [{zsh|sh|ksh|csh} [-o|+o option]... [-c arg]]"},
	{"integer", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "integer [-glLmpRrUuxZ] [name[=value]...]",
	 builtin_output::declares},
	// zsh's `float` is `typeset -E`; `let` evaluates each argument as
	// arithmetic, as `(( ))` does one.
	{"float", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "float [-EFglmprux] [name[=value]...]",
	 builtin_output::declares},
	{"let", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "let arg...", builtin_output::silent},
	{"local", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "local [-ailLmpRrUuxZ] [name[=value]...]",
	 builtin_output::declares},
	{"setopt", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "setopt [option...]"},
	// `sound` (#416) is lesh's own: tones on the audio device, the engine
	// `lesh.sound` drives. Reported by name - there is no `/usr/bin/sound`.
	{"sound", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "sound note|tone|tune|on|off|stop|play|font|volume|available [argument...]"},
	{"typeset", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "typeset [-aiglLmpRrUuxZ] [+gilLmRrUuxZ] [name[=value]...]",
	 builtin_output::declares},
	{"unsetopt", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "unsetopt [option...]"},
	{"wait", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "wait [job...]"},
	// zsh's and bash's: the job keeps running when the shell leaves (#460).
	{"disown", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "disown [job...]"},
	// Job control (#275).
	{"jobs", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "jobs [-lprsd] [job...]"},
	{"fg", builtin_kind::regular, builtin_home::executor, builtin_report::name, "fg [job...]"},
	{"bg", builtin_kind::regular, builtin_home::executor, builtin_report::name, "bg [job...]"},
	// zsh's and bash's `source file [arg...]`: `.`, but the current directory
	// is searched first, and regular, as in zsh (#395).
	{"source", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "source file [arg...]"},
	// ONLY IN SOME PRESETS, and last for it: find_core tells such a row by its
	// place, so every other name is found at the cost of one compare.
	// Only in the lesh preset: fish's abbreviations (#383), and PATH's entries, and
	// paths as text (#502).
	{"abbr", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "abbr [-a] [-p command|anywhere] [-c command]... [--set-cursor[=marker]] name text... | "
	 "abbr -e [-c command]... name... | abbr --rename [-c command]... old new | abbr -q name... | abbr [-l|-s]"},
	{"path", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "path prepend|append|remove|has [-v name] dir... | "
	 "path basename|dirname|extension|normalize|resolve|mtime|sort [option...] [path...] | "
	 "path change-extension [option...] extension [path...] | path filter|is [option...] [path...]"},
	// zsh's `unfunction name...`: `unset -f`, but a name with no function is
	// an error, as zsh reports it.
	{"unfunction", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "unfunction name..."},
	// zsh's (#347): `fc -e -`, the limits by name, and other names for `cd` and
	// `exit`.
	{"r", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "r [old=new ...] [command]"},
	{"limit", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "limit [-hs] [resource [limit]] ..."},
	{"unlimit", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "unlimit [-hs] [resource ...]"},
	{"ttyctl", builtin_kind::regular, builtin_home::table, builtin_report::name, "ttyctl [-fu]"},
	{"bye", builtin_kind::regular, builtin_home::table, builtin_report::name, "bye [n]"},
	{"logout", builtin_kind::regular, builtin_home::table, builtin_report::name, "logout [n]"},
	{"chdir", builtin_kind::regular, builtin_home::table, builtin_report::name},
	// zsh's `unhash` (#444): out of the command hash, the named directories, the
	// functions or the aliases.
	{"unhash", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "unhash [-adfm] name..."},
	{"rehash", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "rehash [-df]"},
	{"zcompile", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zcompile [-URMzkcatm] file [name...]"},
	{"disable", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "disable [-afrsm] [name...]"},
	{"zmodload", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zmodload [-abcdefFilLmpsu] [-P array] [module [name...]]"},
	// zsh's buffer stack: `read -zr` and `print -nz`.
	{"getln", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "getln [-AeE] [name...]"},
	{"pushln", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "pushln [word...]"},
	// A module's (runtime/zsh_modules.h): there while the feature is on.
	{"zstyle", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zstyle [-e] pattern style value... | -L [pattern [style]] | -d [pattern [style...]] | "
	 "-g name [pattern [style]] | -s|-b|-a context style name | -t|-T context style [value...] | "
	 "-m context style pattern"},
	{"zparseopts", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zparseopts [-D] [-E] [-F] [-K] [-M] [-a array] [-A assoc] [-] spec..."},
	{"zformat", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zformat -f|-F name format char:text... | -a array separator name:text..."},
	{"sched", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "sched [-o] [+]time command... | -item"},
	{"strftime", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "strftime [-s name | -n] format [seconds [nanoseconds]] | -r [-q] [-s name | -n] format text"},
	{"zstat", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zstat [-gnNolLtTrs] [-f fd] [-H assoc] [-A array] [-F format] [+element] [file...]"},
	{"stat", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "stat [-gnNolLtTrs] [-f fd] [-H assoc] [-A array] [-F format] [+element] [file...]"},
	{"syserror", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "syserror [-e name] [-p prefix] [number|name]"},
	{"sysread", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "sysread [-c name] [-i fd] [-o fd] [-s size] [-t seconds] [name]"},
	{"syswrite", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "syswrite [-c name] [-o fd] data"},
	{"sysopen", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "sysopen [-arw] [-m mode] [-o options] -u fd|name file"},
	{"sysseek", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "sysseek [-u fd] [-w start|end|current] offset"},
	{"zsystem", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zsystem flock [-er] [-t seconds] [-i seconds] [-f name] file | flock -u fd | supports name"},
	{"echoti", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "echoti capability [parameter...]"},
	{"compctl", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "compctl [option...] [command...]"},
	{"echotc", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "echotc capability [parameter...]"},
	{"zselect", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "zselect [-rwe] [-t hundredths] [-a array] [-A assoc] [fd...]"},
	{"private", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "private [-AEFHLRUZahilmprtux] [name[=value] ...]"},
	{"zregexparse", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "zregexparse [-c] from to text regex..."},
	{"zpty", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "zpty [-be] name command... | -d [name...] | -w [-n] name [text...] | "
	 "-r [-mt] name [variable [pattern]] | -t name | [-L]"},
	{"pcre_compile", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "pcre_compile [-aimsx] pattern"},
	{"pcre_match", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "pcre_match [-b] [-v name] [-a array] [-n offset] text"},
	{"pcre_study", builtin_kind::regular, builtin_home::table, builtin_report::name, "pcre_study"},
	// zsh's, and bash's with its own letters (-a -n -p -s).
	{"enable", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "enable [-afnmprs] [name...]"},
	{"history", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "history [-nrdDfEi] [-t format] [-m pattern] [first [last]]; in bash "
	 "[-c] [-d offset] [n] | -anrw [filename] | -ps arg [arg...]"},
	// Only bash's (#469).
	{"shopt", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "shopt [-pqsu] [-o] [optname...]"},
	{"mapfile", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "mapfile [-d delim] [-n count] [-O origin] [-s count] [-t] [-u fd] [-C callback] "
	 "[-c quantum] [array]", builtin_output::silent},
	{"readarray", builtin_kind::regular, builtin_home::executor, builtin_report::name,
	 "readarray [-d delim] [-n count] [-O origin] [-s count] [-t] [-u fd] [-C callback] "
	 "[-c quantum] [array]", builtin_output::silent},
	{"caller", builtin_kind::regular, builtin_home::table, builtin_report::name, "caller [expr]"},
	{"suspend", builtin_kind::regular, builtin_home::table, builtin_report::name, "suspend [-f]"},
	{"complete", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "complete [-abcdefgjksuv] [-pr] [-DEI] [-o option] [-A action] [-G globpat] [-W wordlist] "
	 "[-F function] [-C command] [-X filterpat] [-P prefix] [-S suffix] [name ...]"},
	{"compgen", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "compgen [-V varname] [-abcdefgjksuv] [-o option] [-A action] [-G globpat] [-W wordlist] "
	 "[-F function] [-C command] [-X filterpat] [-P prefix] [-S suffix] [word]"},
	{"compopt", builtin_kind::regular, builtin_home::table, builtin_report::name,
	 "compopt [-o|+o option] [-DEI] [name ...]"},
}};
// The rows only some presets have: the lesh preset's own, zsh's alone, then
// `enable` and `history`, zsh's and bash's, then bash's alone.
inline constexpr size_t kLeshBuiltins = 2;
inline constexpr size_t kZshBuiltins = 38;
inline constexpr size_t kModuleBuiltins = 23;  // the last of them
inline constexpr size_t kSharedBuiltins = 2;
inline constexpr size_t kBashBuiltins = 8;
// The table without bash's own rows: what `help`, the completer and a shell in
// any other preset see.
inline constexpr std::span<const builtin_descriptor, kBuiltinTable.size() - kBashBuiltins>
	kBuiltinRegistry{kBuiltinTable.data(), kBuiltinTable.size() - kBashBuiltins};

// ---------------------------------------------------------------------------
// `bind`, and the link boundary it sits on (#117 decision 7, #118).
//
// THE PROBLEM, stated once so nobody re-discovers it: the keymap registry lives
// in leshper (spec §6.4) and `lesh_runtime` does not link `lesh_leshper` -
// CMakeLists puts `lesh` on `lesh_runtime lesh_syntax lesh_ui` and nothing else,
// which is the rule that keeps the editor out of the shell's dependency graph.
// A builtin in this file therefore CANNOT call a keymap function directly, and
// making it able to would mean linking the whole editor into every
// non-interactive `lesh -c` invocation.
//
// THE SHAPE, and it is the one A-5 already uses in the other direction: an
// interface declared on the side that needs it, implemented at the wiring site
// that links both. `leshper::host` is the editor's version - the editor declares
// the one shape it needs of whatever drives it, and `ui::editor_host` fills it in
// over shell state. This is the mirror image: the runtime declares what `bind`
// needs to say, and the session hands it a leshper-backed implementation when it
// starts an interactive one.
//
// Until that wiring exists there is no console installed, and `bind` says so
// rather than pretending: a non-interactive shell has no line editor, exactly as
// bash's `bind` warns when line editing is off.
class binding_console {
public:
	virtual ~binding_console();
	LESH_TL_CLASS_HEAP

	binding_console(const binding_console&) = delete;
	binding_console& operator=(const binding_console&) = delete;

	// How an operation ended. One space for all four verbs, because `bind`'s job
	// is to turn each into a message and a status, and a per-verb enum would make
	// that four switches that drift.
	enum class outcome {
		ok,
		no_such_keymap,
		no_such_action,
		bad_notation,
	};

	// `bind -l`: every keymap's name, sorted.
	virtual void keymap_names(tl::vector<tl::small_string>& into) const = 0;

	// `bind -a` (#256): every registered action's name, sorted. Raw registry
	// names: an action `bind_function` made is in here under its own name, and
	// `function_of` is how the builtin shows it as the function's.
	virtual void action_names(tl::vector<tl::small_string>& into) const = 0;

	// `bind -N name [from]`: creates, optionally as a copy. `from` empty means an
	// empty keymap.
	virtual outcome create_keymap(std::string_view name, std::string_view from) = 0;

	// `bind [-m map] keys action`: binds `keys`, written in vim notation, to the
	// named action. An empty action unbinds - which is all `bind -r` is (#256).
	virtual outcome bind_key(std::string_view keymap, std::string_view notation,
	                         std::string_view action) = 0;

	// `bind [-m map] keys`: what those keys run, empty when nothing.
	virtual outcome lookup_key(std::string_view keymap, std::string_view notation,
	                           tl::small_string& action_out) const = 0;

	// `bind [-m map]`: every binding, as notation and action, in table order.
	virtual outcome list_bindings(std::string_view keymap,
	                              tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const = 0;

	// `bind -x [-m map] keys function` (#186): binds `keys` to run the shell
	// function `function` with the terminal. The function is NOT looked up here:
	// bash's `bind -x` and zsh's `zle -N` both accept a name nothing defines yet,
	// which is what lets an rc file bind a key before it sources the plugin that
	// defines the function. A missing function is reported when the key is
	// pressed.
	virtual outcome bind_function(std::string_view keymap, std::string_view notation,
	                              std::string_view function) = 0;

	// Whether `action` - a name `lookup_key` or `list_bindings` answered - is
	// the one `bind_function` made for a shell function, and which. This is
	// what lets the listing print `-x KEYS FUNCTION`, the operands that rebuild
	// the binding, rather than the editor's internal name for it.
	[[nodiscard]] virtual bool function_of(std::string_view action,
	                                       tl::small_string& function_out) const = 0;

	// --- zsh's `bindkey` and `zle` (#369) ----------------------------------
	//
	// A zsh key sequence is the BYTES a terminal sends. These verbs take them
	// as bytes and decode them here, with the editor's own input decoder, so
	// `^[[A` and `^[OA` both bind the key `<Up>` - the keymap still holds key
	// events and a keypress still looks up nothing but them.

	// Whether `keymap` exists (`bindkey -M`, `bindkey -l NAME`).
	[[nodiscard]] virtual bool has_keymap(std::string_view keymap) const = 0;

	// `bind_key`, with the sequence as bytes. An empty action unbinds.
	// `bad_notation` when the bytes decode to no key, or to something that is
	// not a key (a paste).
	virtual outcome bind_bytes(std::string_view keymap, std::string_view bytes,
	                           std::string_view action) = 0;

	// What the sequence runs in `keymap` alone: its binding, or for a single key
	// nothing binds, what the keymap does with it - `self_insert` for a
	// printable in a keymap that types, the keymap's default action - and
	// empty when nothing.
	virtual outcome lookup_bytes(std::string_view keymap, std::string_view bytes,
	                             tl::small_string& action_out) const = 0;

	// Every binding the legacy encoding can spell, as the bytes a terminal
	// sends and the action, sorted by the bytes. A sequence two keys share
	// (`<C-h>` and the Backspace key both send `^H`) is listed once.
	virtual outcome list_bytes(
		std::string_view keymap,
		tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const = 0;

	// `zle -N NAME FUNCTION`: the widget NAME runs the shell function FUNCTION
	// with `$BUFFER` and friends, through `bind -x`'s door. Redefining a widget
	// re-points every key already bound to it. False when the registry refused
	// the action.
	virtual bool define_widget(std::string_view name, std::string_view function) = 0;

	// `bindkey KEYS NAME`, once the keys are bound to the action that is NAME: zsh
	// has several names for some of lesh's actions, and a function given to one of
	// them (`zle -N`) is for the keys bound by that name (#488).
	virtual void bound_by_name(std::string_view keymap, std::string_view bytes,
	                           std::string_view name);

	// The action a user widget is bound through, made when there is none yet -
	// so `bindkey KEY NAME` before `zle -N NAME` binds, as zsh's does. A widget
	// nothing defined does nothing when its key is pressed.
	virtual bool widget_action(std::string_view name, tl::small_string& action_out) = 0;

	// Whether `zle -N` defined NAME.
	[[nodiscard]] virtual bool widget_defined(std::string_view name) const = 0;

	// The function of the widget NAME, empty for one that is no function. False
	// when there is no such widget.
	[[nodiscard]] virtual bool widget_function(std::string_view name,
	                                           tl::small_string& function_out) const = 0;

	// `zle -A OLD NEW` for an OLD that is lesh's own: NEW runs the action, as
	// zsh's `_orig-widget` names do. An empty ACTION takes NEW away.
	virtual bool alias_widget(std::string_view name, std::string_view action) = 0;
	// The action such a widget runs, empty for any other.
	[[nodiscard]] virtual std::string_view widget_alias(std::string_view name) const = 0;

	// `zle -l`: every defined widget and its function, sorted by name.
	virtual void widgets(
		tl::vector<std::pair<tl::small_string, tl::small_string>>& into) const = 0;

	// `bindkey -s`: the action that types `bytes` as though they were typed,
	// one per distinct string.
	virtual bool macro_action(std::string_view bytes, tl::small_string& action_out) = 0;

	// What made `action`, when a verb above did: a widget's name or a macro's
	// bytes in `text_out`. What the listing prints instead of the action.
	enum class maker : std::uint8_t { none, widget, macro };
	[[nodiscard]] virtual maker made_by(std::string_view action,
	                                    tl::small_string& text_out) const = 0;

protected:
	binding_console() = default;
};

// The console lives on `shell_state` (#134): `state.set_binding_console(&c)`
// installs it for that shell and `state.console()` is what `bind` asks. It moved
// off file scope the moment there was a loop to own it, exactly as the note that
// stood here said it would - so two shells in one process (a test's, and the
// one under it) can no longer be handed each other's keymaps.

// ---------------------------------------------------------------------------
// The prompt, and the same link boundary again (#157, spec §6.10).
// ---------------------------------------------------------------------------
//
// THE SAME PROBLEM AND THEREFORE THE SAME SHAPE - §6.10 says so in as many
// words: "`prompt_console` beside `binding_console`". The prompt registry, the
// composer and the tick wheel live in the host (`src/ui/prompt/prompt.h`; they
// were leshper's until #170), and `lesh_runtime` does not link `lesh_ui`; a
// builtin in this file cannot call `engine::add_module` any more than it can
// call a keymap function. So the runtime declares what a configuration builtin
// needs to SAY, and the ui layer - `src/ui/session.cpp`, which owns the engine -
// hands it an engine-backed implementation for the life of a session.
//
// `builtin_prompt` IS THE CALLER, and it arrived after the seam rather than with
// it. §6.10 scoped v1 to "the registry, the composer, the tick wheel, a
// `constexpr` default prompt table, and configuration through the ABI" and left
// the `bind`-shaped builtin and the `{module:style:type}` template language as
// the recorded follow-up, because the builtin's operand grammar IS the template
// language's grammar and inventing half of it early would have been inventing
// the half that has to be kept. What v1 needed from this class was that the seam
// exist and be installed the day the session starts - and it paid off exactly
// there: the builtin found a console rather than a reason to re-open the
// argument, and adding `set` and `text` below was the whole of the change.
//
// The C ABI verbs (`lesh_prompt_set_placements` and friends) are the other
// caller, and the language-neutral one NG-4 says the Lua binding reuses unchanged. They
// reach the engine through the registry, not through here: this is the in-tree
// C++ door, and the two are deliberately not layered on one another.
class prompt_console {
public:
	virtual ~prompt_console();
	LESH_TL_CLASS_HEAP

	prompt_console(const prompt_console&) = delete;
	prompt_console& operator=(const prompt_console&) = delete;

	// Which prompt is being configured. §6.10's two v1 surfaces, each with its right
	// side in its own template (#516). It mirrors
	// leshper's own `surface_id` and is deliberately a SECOND enum rather than a
	// shared one - a shared one would be a header of leshper's included here,
	// which is the link the whole arrangement exists to avoid.
	enum class surface : std::uint8_t {
		left,
		continuation,
	};

	// How an operation ended, one space for every verb - `binding_console`'s
	// reasoning, and it applies unchanged: the caller's job is to turn each into
	// a message and a status, and a per-verb enum would make that several
	// switches that drift.
	//
	// TWO ROWS ARE GONE, and it is worth saying which and why. `no_such_module`
	// and `unbalanced_group` belonged to four ASSEMBLY verbs - `add_module`,
	// `add_literal`, `open_group`, `close_group`, one call per element - that
	// this console carried before the template language existed. The owner's
	// #157 ruling made the whole-surface forms the only configuration doors
	// (`set` here, `lesh_prompt_set_placements` on the ABI), both atomic and both
	// resolving a module through the identical rule, so the per-element verbs
	// had no caller left and were a second, weaker spelling of the first. They
	// were also the one place a refusal lost its reason: "unknown module" and
	// "the module refused its argument" collapsed into `no_such_module`, where
	// `set`'s sentence names the byte.
	enum class outcome {
		ok,
		bad_template,
	};

	// Every registered module's name, sorted. The listing verb, `bind -l`'s
	// opposite number.
	virtual void module_names(tl::vector<tl::small_string>& into) const = 0;

	// Empties a surface. A prompt configured from nothing starts here.
	virtual outcome clear(surface which) = 0;

	// Puts the shipped default table back, which is also how a user undoes a
	// configuration without restarting the shell.
	virtual outcome use_default(surface which) = 0;

	// THE PAIR THE `prompt` BUILTIN IS WRITTEN AGAINST (#157). A builtin holding a
	// single operand has a STRING, and the string is the template language;
	// somebody has to turn it into elements, and that somebody is on the far side
	// of this line, because only that side has the registry to resolve a module
	// name against.
	//
	// `set` PARSES ONCE, AT SET TIME, AND SWAPS ATOMICALLY. A template that will
	// not parse leaves the previous prompt standing - there is no half-applied
	// state to see, and no shell left with a prompt it cannot draw, which is the
	// failure mode a per-element interface makes reachable by construction. That
	// promise is the console side's to keep; the builtin only reports what it is
	// told.
	//
	// `error_out` IS A HUMAN SENTENCE, printed verbatim after "prompt: ". The
	// wording belongs to the console because the PARSER does: the template
	// language lives across the link boundary, in leshper, and only that side can
	// say which byte of `{git:*:branch` was the mistake. A runtime-side wording
	// would be a second, worse description of a failure it cannot see.
	virtual outcome set(surface which, std::string_view template_text,
	                    tl::small_string& error_out) = 0;

	// The SOURCE STRING the surface was last set from - the template text itself,
	// not a rendering of it and not a walk of the elements it produced.
	//
	// This is what makes bare `prompt` printable at all. The alternative was an
	// introspection door - list the elements, ask each one its kind and argument,
	// spell the template back out - and §6.10 recorded that door closed: it would
	// put the element vocabulary on this side of the boundary, where every new
	// module kind becomes a new enumerator in a runtime header. Remembering the
	// bytes that were handed in costs one `std::string` per surface and keeps the
	// vocabulary where it belongs. The shipped default answers its own canonical
	// template text - `{path}> ` - because that string is what the default IS
	// (#157: it is compiled from that spelling), so bare `prompt` on a fresh shell
	// prints the prompt on screen rather than an empty line. Empty is reserved for
	// a surface assembled placement by placement, which has no template string at
	// all; that prints as an empty line rather than as an error.
	virtual void text(surface which, tl::small_string& out) const = 0;

	// The theme the left prompt is (#514), and whether it is a file of the user's
	// (`own`); false when it is none, or another prompt than the engine's shows.
	[[nodiscard]] virtual bool theme(tl::small_string& name, bool& own) const {
		(void)name;
		(void)own;
		return false;
	}

protected:
	prompt_console() = default;
};

// Installed the same way and in the same place: `state.set_prompt_console(&c)`,
// read back through `state.prompts()`. Null in every non-interactive shell, for
// the same reason `console()` is - a `lesh -c` has no line editor and therefore
// no prompt engine, and the honest answer to configuring one is that there is
// none.

// ---------------------------------------------------------------------------
// The line being edited, as variables (#186, spec §6.4 and §6.8).
// ---------------------------------------------------------------------------
//
// `$BUFFER`, `$LBUFFER`, `$RBUFFER` and `$CURSOR` - zsh's names, because atuin,
// fzf, zoxide and mcfly all target them - resolved through ONE console the host
// installs, on the shape `binding_console` and `prompt_console` already have:
// the runtime declares what it needs to ask, `src/ui/` implements it over the
// editor, and `lesh_runtime` still links nothing above itself.
//
// WHEN THEY MEAN ANYTHING. While a function bound with `bind -x` runs, reads
// give the line and the cursor the user left when they pressed the key, and
// writes are collected and land as ONE edit when the function returns (last
// write wins). At any other moment of an interactive shell they read as unset
// and a write is refused - "not editing". A shell with no console installed (a
// `lesh -c`, a script) has no line editor, and the four names are ordinary
// variables there, which is zsh's answer outside a widget too.
//
// `$CURSOR` COUNTS CHARACTERS, not bytes: zsh's does (`CURSOR=2` on `é中x`
// puts `é中` in `$LBUFFER`), and a widget written for zsh does arithmetic on it.
//
// #102's `vared` is the same console in the opposite direction - a builtin that
// starts an edit rather than a key that interrupts one. Step 2 of #186 is the
// third verb, `queue_action`: the `leshper` builtin's door to the editor's own
// actions (`leshper accept-line`), queued by REGISTRY NAME and run when the
// function returns, after its writes have landed.
class editor_console {
public:
	virtual ~editor_console();
	LESH_TL_CLASS_HEAP

	editor_console(const editor_console&) = delete;
	editor_console& operator=(const editor_console&) = delete;

	enum class variable : std::uint8_t {
		buffer,    // BUFFER
		lbuffer,   // LBUFFER: the text before the cursor
		rbuffer,   // RBUFFER: the text from the cursor on
		cursor,    // CURSOR: the cursor, in characters
	};

	enum class outcome : std::uint8_t {
		ok,
		not_editing,    // no bound function is running
		not_a_number,   // `CURSOR=abc`
	};

	// Which of the four `name` is. False for every other name, and cheap: it is
	// asked on every variable read and write of an interactive shell.
	[[nodiscard]] static bool variable_named(std::string_view name, variable& out) noexcept;

	// Whether a bound function is running, which is the window both verbs below
	// mean anything in.
	[[nodiscard]] virtual bool editing() const noexcept = 0;

	// The value, or false when not editing. The view is valid until the next
	// call of either verb.
	virtual bool read(variable which, std::string_view& out) = 0;

	// Collects a write, visible to the next read at once and applied to the
	// editor when the function returns.
	virtual outcome write(variable which, std::string_view value) = 0;

	// Queues the editor action registered as `action` (`accept_line`) to run
	// when the function returns, AFTER its writes land - so the line an
	// `accept_line` accepts is the function's final buffer, whatever order the
	// two were asked for in, which is zsh's `zle accept-line` (measured, zsh
	// 5.9). In the order asked, and a name already queued is not queued again:
	// zsh's accept-line is a flag, and asking twice runs the line once.
	// `not_editing` outside a bound function.
	virtual outcome queue_action(std::string_view action) = 0;

	// zsh's buffer stack, for `print -z` and `read -z` (#347): the newest line
	// on it is what the next prompt starts with. False when there is none.
	virtual void push_line(std::string_view text) = 0;
	virtual bool pop_line(tl::string& out) = 0;

	// `zle -F fd handler` (#486): while the line is edited and `fd` has
	// something to read, `function` runs with the descriptor as its argument.
	struct descriptor_watch {
		int fd = -1;
		bool widget = false;  // -w: `name` is a widget
		tl::small_string name;
		tl::small_string function;
	};
	// One of the same descriptor replaces it.
	virtual void watch(descriptor_watch&& one) = 0;
	// False when nothing watched it.
	virtual bool unwatch(int fd) = 0;
	[[nodiscard]] virtual std::span<const descriptor_watch> watches() const noexcept = 0;

	// THE WIDGET A FUNCTION RUNS FOR (#488), and what its parameters say. A
	// console with no editor behind it keeps the defaults.
	struct widget_call {
		tl::small_string widget;    // $WIDGET
		tl::small_string function;  // $WIDGETFUNC
		tl::small_string argument;  // the one zsh gives some hooks
		bool has_argument = false;
		tl::small_string keys;      // $KEYS
		std::optional<std::uint32_t> numeric;
		// Runs with the line on the screen and the terminal in the editor's modes,
		// as in zsh: a widget of zsh's own that the user gave a function.
		bool in_place = false;
		// The action of the key, where that is another one than the widget's.
		std::string_view stands_for;
		// A trap at the prompt: it sees the line, and what it writes there is dropped.
		bool reads_only = false;
	};
	struct widget_facts {
		std::string_view keymap = "main";
		std::string_view cut;         // $CUTBUFFER
		std::string_view suggestion;  // $POSTDISPLAY: what is drawn after the line
		std::size_t mark = 0;         // in characters, as $CURSOR
		bool region_active = false;
		std::size_t pending = 0;      // keys typed and not read yet
		std::size_t history_back = 0; // entries between the line and the newest
	};
	[[nodiscard]] virtual widget_facts facts();
	virtual void set_region(std::size_t mark, bool active);
	virtual void set_cut(std::string_view text);

	// `zle WIDGET` for an action of lesh's own: runs it now, on the text as the
	// function left it, and the next read sees what it did. What ends the line
	// or opens a list waits for the function's end, as `queue_action` does.
	virtual outcome run_action(std::string_view action, std::optional<std::uint32_t> numeric);
	// The paste a widget runs for: `zle .bracketed-paste VAR`.
	[[nodiscard]] virtual std::string_view paste();
	// `zle -K`: false when there is no such keymap.
	virtual bool use_keymap(std::string_view zsh_name);
	virtual void type(std::string_view bytes);             // `zle -U`
	// `read -k` in a widget: the next character already typed, appended to OUT.
	// False when the terminal has to be asked.
	virtual bool next_typed(tl::string& out);
	virtual void show_message(std::string_view text);      // `zle -M`
	// `zle -R`: the line painted now, with TEXT below it until the next one.
	virtual void redisplay(std::string_view text = {});
	virtual void reset_prompt();                           // `zle reset-prompt`
	// `zle -I`, and before a complaint: what is written next stands where the
	// line is, and the line is painted again below it.
	virtual void make_room();
	// `vared`: TEXT edited on a line of its own under PROMPT. `ended` is Ctrl-D,
	// `unavailable` says there is no terminal to do it on, `left` that a widget
	// ran `exit`.
	enum class edited : std::uint8_t { accepted, interrupted, ended, unavailable, left };
	virtual edited edit_value(tl::small_string& text, std::string_view prompt,
	                          std::string_view right_prompt, std::string_view keymap,
	                          bool eof_ends);

	// $LASTWIDGET, and the scope of the parameters of the call that runs.
	tl::small_string last_widget;
	// `visual-line-mode`'s region: $REGION_ACTIVE is 2. lesh draws it as any
	// other; a plugin works out the lines itself.
	bool region_of_lines = false;
	class widget_scope* scope = nullptr;

protected:
	editor_console() = default;
};

// The parameters zsh gives a widget's function - $WIDGET, $KEYMAP, $KEYS and
// the rest - as locals round the call (#488), so they are gone after it and no
// variable lookup asks for them. `take` hands what the function wrote to $MARK,
// $REGION_ACTIVE and $CUTBUFFER to the editor, `show` reads the editor again:
// before and after each `zle` that runs something.
class widget_scope {
public:
	widget_scope(shell_state& state, editor_console& editor,
	             const editor_console::widget_call& call);
	~widget_scope();
	widget_scope(const widget_scope&) = delete;
	widget_scope& operator=(const widget_scope&) = delete;

	void take();
	void show();
	void count_pending();
	[[nodiscard]] const editor_console::widget_call& call() const noexcept { return _call; }

private:
	void set(std::string_view name, std::string_view value);
	void set(std::string_view name, std::size_t value);

	shell_state& _state;
	editor_console& _editor;
	const editor_console::widget_call& _call;
	widget_scope* const _outer;
	tl::small_string _cut;  // as `show` gave them
	std::size_t _mark = 0;
	bool _region = false;
};

// Installed like the other two: `state.set_editor_console(&c)` by the session,
// read back through `state.editor()`, null in every non-interactive shell.

// ---------------------------------------------------------------------------
// The history console (#251)
// ---------------------------------------------------------------------------
//
// `leshper import atuin [path]` writes lesh's history file, which `src/ui/`
// owns - the store, its vacuum, the SQLite reader - and the runtime may not
// name. The console's shape for the same reason the three above have it: the
// runtime declares the verb, `shell_state` holds a borrowed pointer, and the
// wiring site that links both halves installs the implementation.
class history_console {
public:
	virtual ~history_console();
	LESH_TL_CLASS_HEAP

	history_console(const history_console&) = delete;
	history_console& operator=(const history_console&) = delete;

	struct import_result {
		std::size_t imported = 0;
		std::size_t skipped = 0;
		tl::small_string error;   // empty on success
	};

	// atuin's `history.db` at `path` into lesh's history. Never writes `path`.
	virtual import_result import_atuin(std::string_view path) = 0;

	// `fc` (#274): this shell's history, NEWEST FIRST, the line running now
	// excluded - so the first entry is `fc`'s "previous command". `fn` answers
	// false to stop. The base has no history at all, which is what a
	// non-interactive shell's `fc` sees (bash's answer there too: `fc -l` lists
	// nothing, `fc -s` finds no command); the interactive session overrides it
	// over its store.
	virtual void for_each_event_newest_first(
		lesh::tl::function_ref<bool(std::string_view)> fn) const;

	// `fc -s` and `fc -e` (#274): the command line they ran takes the place of
	// the `fc` line in the history, as it does in bash and zsh, so Up recalls
	// what ran rather than the `fc` that ran it. The base records nothing.
	virtual void replace_current(std::string_view command);

	// The same events with what is known of each, for zsh's `fc -l` with times
	// and `$history` (#347): seconds since 1970, and -1 for an unknown length.
	struct record {
		std::string_view text;
		std::uint64_t when = 0;
		std::int64_t duration_ms = -1;
	};
	virtual void for_each_record_newest_first(
		lesh::tl::function_ref<bool(const record&)> fn) const;
	// The line running now, which `$history[$HISTCMD]` is; empty for none.
	[[nodiscard]] virtual std::string_view current() const;
	// `print -s`: a line for the history that nobody typed. The base keeps it
	// for as long as the shell runs, which is a script's whole history in zsh.
	virtual void append(std::string_view line);
	// The line an interactive shell without the editor is about to run (#347):
	// kept like `append`'s, and `current` until the next one is read.
	void run_typed(std::string_view line);

protected:
	history_console() = default;

private:
	struct added;
	added* _added = nullptr;  // append's lines, made at the first
};

// ---------------------------------------------------------------------------
// The utilities #274 added: umask, ulimit, type, hash, and fc's listing half.
// ---------------------------------------------------------------------------
//
// Defined in builtins_utility.cpp - builtins.cpp was past three thousand lines
// - and named here only so the handler table there can hold them.
namespace utility {
builtin_result umask(shell_state& state, char** argv);
builtin_result ulimit(shell_state& state, char** argv);
builtin_result type(shell_state& state, char** argv);
// `command -V name...` in bash: `type`'s answers, with `who` in front of a
// complaint; 1 when none of the names was found.
int describe_names(shell_state& state, const char* who, char* const* names);
builtin_result hash(shell_state& state, char** argv);
} // namespace utility

// Whether bash's $HISTIGNORE or `set +o history` keeps a line typed at the
// prompt out of the history (#469, builtin_history.cpp).
[[nodiscard]] bool bash_history_refuses(const shell_state& state, std::string_view line);

// `printf` (#299), defined in builtin_printf.cpp.
builtin_result builtin_printf(shell_state& state, char** argv);
// strftime's text for `when`, under the shell's exported $TZ.
void put_strftime(const shell_state& state, std::string_view format, std::time_t when,
                  lesh::tl::string& out);

// `sound` (#416), defined in builtin_sound.cpp.
builtin_result builtin_sound(shell_state& state, char** argv);

// `path` (#502), defined in builtin_path.cpp.
builtin_result builtin_path(shell_state& state, char** argv);
// `abbr` (#383), defined in builtin_abbr.cpp.
builtin_result builtin_abbr(shell_state& state, char** argv);
// What a call of it does besides writing standard output, from its words alone:
// what decides whether a `$( )` may run it in the shell.
enum class path_effect : std::uint8_t {
	none,         // text, or a look at the list
	asks_files,   // stat, access or realpath of its operands
	reads_input,  // no operand: the paths come from standard input
	assigns,      // PATH, or the variable `-v` names
};
[[nodiscard]] path_effect path_effect_of(char* const* argv);
// One subcommand: what runs it, and what its completion says about it.
struct path_command {
	std::string_view name;
	std::string_view description;
	std::string_view operand;  // by name
	std::span<const args::option> options;
	builtin_result (*run)(shell_state& state, const path_command& self, char** argv);
	path_effect effect;        // with an operand given
};
[[nodiscard]] std::span<const path_command> path_commands() noexcept;
// The words `-t`, `-p` and `--key` take, for the completion.
[[nodiscard]] std::span<const std::string_view> path_option_words(std::string_view option) noexcept;

// zsh's `bindkey` and `zle` (#369), defined in builtin_bindkey.cpp.
builtin_result builtin_bindkey(shell_state& state, char** argv);
// $termcap (#488), by echotc's names; builtin_echoti.cpp's.
[[nodiscard]] bool termcap_value(const shell_state& state, std::string_view name, tl::string& out);
void for_each_termcap_name(tl::function_ref<void(std::string_view)> visit);
// `vared` (#488).
builtin_result builtin_vared(shell_state& state, char** argv);
// The `zle` words that need a line being edited (#488), builtin_zle_call.cpp's.
builtin_result zle_in_widget(shell_state& state, char** at);
builtin_result builtin_zle(shell_state& state, char** argv);

// `print` (#294), zsh's, defined in builtin_print.cpp.
builtin_result builtin_print(shell_state& state, char** argv);
builtin_result builtin_pushln(shell_state& state, char** argv);
// zsh's `echo`, which `echo` is when bsdecho is off (#341); same file.
// `bsd` is zsh's echo under its own bsdecho: escapes only after -e.
builtin_result zsh_echo(shell_state& state, char** argv, bool bsd = false);

// `typeset`, `declare`, `local`, `integer`, `setopt` and `unsetopt` (#285),
// defined in builtin_typeset.cpp.
builtin_result builtin_typeset(shell_state& state, char** argv);
// bash's `set` and `declare` with nothing after them (#469): every variable as
// `name=value`, then every function.
class output_sink;
class listing_sink;
void list_bash_variables(const shell_state& state, listing_sink& out);
builtin_result builtin_setopt(shell_state& state, char** argv);
// bash's `shopt` (#469), builtin_shopt.cpp.
builtin_result builtin_shopt(shell_state& state, char** argv);
// Completions as bash's scripts keep them (builtin_complete.cpp).
builtin_result builtin_complete(shell_state& state, char** argv);
builtin_result builtin_compgen(shell_state& state, char** argv);
builtin_result builtin_compopt(shell_state& state, char** argv);
builtin_result builtin_history(shell_state& state, char** argv);  // builtin_history.cpp
builtin_result builtin_limit(shell_state& state, char** argv);    // builtin_limit.cpp
// Whether the option `word` names is on, as `[[ -o word ]]` asks (#320).
enum class option_query { off, on, unknown };
[[nodiscard]] option_query query_option(const shell_state& state, std::string_view word);
// `set -o word` as zsh reads it, any option `setopt` names: false when there
// is no such option or it may not change.
[[nodiscard]] bool set_option_word(shell_state& state, std::string_view word, bool enable);
// `set -o` and `set +o` as zsh prints them: every option there is.
void list_every_option(const shell_state& state, bool commands);
// The same, saying why a word was not applied: no such option, or one zsh
// refuses to change (`interactive`, ...). `lesh.opt`'s write (#415).
enum class option_change { applied, unknown, refused };
[[nodiscard]] option_change change_option_word(shell_state& state, std::string_view word,
                                               bool enable);
// builtin_bash_bind.cpp: bash's forms of `bind`, and a key of `bind -x` pressed.
// False when `name` is not such a command but a function's name.
// Whether a command line of `bind` is lesh's own form and not bash's.
[[nodiscard]] bool is_lesh_bind(char* const* argv) noexcept;
builtin_result run_bash_bind(shell_state& state, char** argv);
bool run_bash_key_command(shell_state& state, std::string_view name,
                          int (*run)(void* self, std::string_view source), void* self);
// bash's names for `set -o` (#469, builtin_shopt.cpp): one set, and the
// listing, `reusable` as the commands that set them.
[[nodiscard]] option_change set_bash_option(shell_state& state, std::string_view name, bool enable);
class output_sink;
// The names that are on, joined by colons: $SHELLOPTS, or $BASHOPTS.
void join_bash_options(const shell_state& state, bool set_names, lesh::tl::string& out);
void list_bash_options(const shell_state& state, output_sink& out, bool reusable);
[[nodiscard]] bool is_bash_option_name(std::string_view name) noexcept;
[[nodiscard]] bool is_bash_option_on(const shell_state& state, std::string_view name);
// The `set -o` name of an option letter, empty for one bash does not have.
[[nodiscard]] std::string_view bash_option_name(char letter) noexcept;
// `$-` in the bash preset.
void join_bash_flags(const shell_state& state, lesh::tl::string& out);
// Which of them are on, a bit each, and that put back: `local -`.
[[nodiscard]] uint32_t bash_set_options(const shell_state& state) noexcept;
void restore_bash_set_options(shell_state& state, uint32_t on);
// The names in order, for `compgen -A setopt`; empty past the last.
[[nodiscard]] std::string_view bash_option_name_at(size_t row) noexcept;
// What `enable` lists in the bash preset, in its order.
enum class builtin_choice : uint8_t { all, enabled, disabled };
void list_bash_builtins(const shell_state& state, builtin_choice which,
                        lesh::tl::vector<std::string_view>& into);
// $SHELLOPTS or $BASHOPTS as the environment brought it: each name turned on.
void take_bash_option_list(shell_state& state, bool set_names, std::string_view list);
// One shopt option (a row of shopt::kTable), and the listing of all.
[[nodiscard]] option_change change_shopt(shell_state& state, size_t row, bool on);
void list_shopt(const shell_state& state, output_sink& out, bool reusable);
// The option row (zsh_opt::at) a word names as `setopt` and `emulate -o` read
// it - zsh's spelling rules, an alias resolved, a `no` turning it around in
// `enable` - or -1. The command line's `-o NAME` falls back to it (#329).
// An option word of letters, `-Jk` or `+o name`, for `setopt` and zsh's `set`:
// how many words it took, or 0 with the error reported.
[[nodiscard]] size_t apply_letter_word(shell_state& state, std::string_view who, char** words,
                                       bool on);
[[nodiscard]] int option_row_named(std::string_view word, bool& enable);
builtin_result builtin_unsetopt(shell_state& state, char** argv);

// `fc` (#274), whose `-s` and `-e` forms RUN a command line: `run(self,
// text)` is the executor's `eval`, and its status is `fc`'s.
using source_runner = int (*)(void* self, std::string_view source);
[[nodiscard]] int run_fc(shell_state& state, char** argv, source_runner run, void* self);
// zsh's, and its `r` and `history` (builtin_fc.cpp); argv[0] says which.
[[nodiscard]] int run_zsh_fc(shell_state& state, char** argv, source_runner run, void* self);
// zsh's $HISTCMD: the number `fc` will give the line running now.
[[nodiscard]] uint64_t zsh_history_number(const shell_state& state);

// `emulate` (#286), defined in builtin_typeset.cpp. `run(self, text)` is the
// executor's `eval`, which `-c` runs its argument with.
[[nodiscard]] int run_emulate(shell_state& state, char** argv, source_runner run, void* self);

// Printing functions back as text, builtin_functions.cpp. `functions` is the
// executor's for `autoload`'s reason: `-c` and `-u NAME` load or mark
// autoloads, which is running shell text - `run(self, text)`.
[[nodiscard]] int run_functions(shell_state& state, char** argv, source_runner run, void* self);
// `typeset -f`/`+f`, `declare -f`/`-F`: builtin_typeset hands an option list
// with an `f` or `F` in it here.
builtin_result typeset_functions(shell_state& state, char** argv);
// zsh's `hash` and `rehash` (#444, #418), named_directories.cpp. `hash` is
// zsh's in the lesh and zsh presets, but for bash's `-l`, `-p` and `-t`.
[[nodiscard]] bool hash_is_zshs(const shell_state& state, char* const* argv) noexcept;
builtin_result zsh_hash_builtin(shell_state& state, char** argv);
builtin_result builtin_zcompile(shell_state& state, char** argv);
builtin_result builtin_unhash(shell_state& state, char** argv);
// `functions -M` and `+M` (#444), math_functions.cpp: `string` is `-s`, `match`
// `-m`. The status.
int math_functions(shell_state& state, char** operands, bool remove, bool string, bool match);
// zsh's modules (#347), over runtime/zsh_modules.h.
builtin_result builtin_zmodload(shell_state& state, char** argv);
builtin_result builtin_zstyle(shell_state& state, char** argv);
// The values `zstyle` holds for style `name` in `context`, or null.
[[nodiscard]] const style_values* style_row(const shell_state& state, std::string_view context,
                                            std::string_view name) noexcept;
builtin_result builtin_zparseopts(shell_state& state, char** argv);
builtin_result builtin_zformat(shell_state& state, char** argv);
builtin_result builtin_strftime(shell_state& state, char** argv);
// zsh/sched. When the first command is due, in seconds since the epoch; zero
// without one, which is all the line editor looks at.
inline std::time_t next_scheduled = 0;
builtin_result builtin_sched(shell_state& state, char** argv);
// Takes the first command off the list if its time has come.
[[nodiscard]] bool take_scheduled(tl::small_string& command);
void forget_scheduled() noexcept;
// Each entry of $zsh_scheduled_events.
void each_scheduled(void (*see)(void*, std::string_view), void* ctx);
// `zpty`'s commands belong to the shell that made them.
void forget_ptys() noexcept;
builtin_result builtin_zstat(shell_state& state, char** argv);
builtin_result builtin_syserror(shell_state& state, char** argv);
builtin_result builtin_sysread(shell_state& state, char** argv);
builtin_result builtin_syswrite(shell_state& state, char** argv);
builtin_result builtin_sysopen(shell_state& state, char** argv);
builtin_result builtin_sysseek(shell_state& state, char** argv);
builtin_result builtin_echoti(shell_state& state, char** argv);
builtin_result builtin_echotc(shell_state& state, char** argv);
builtin_result builtin_compctl(shell_state& state, char** argv);
// zsh/pcre (builtin_pcre.cpp): the three builtins, `text -pcre-match pattern`,
// and whether the system has the library.
builtin_result builtin_pcre(shell_state& state, char** argv);
[[nodiscard]] int match_pcre_condition(shell_state& state, std::string_view text,
                                       std::string_view pattern);
[[nodiscard]] bool has_pcre();
// For the tests: from now on libpcre2 only, or the usual choice again.
[[nodiscard]] bool use_pcre2(bool on);
// zsh/zutil's `zregexparse`. `run` runs code and gives its status; false when
// the code left - `return`, `exit`, an abandoned command.
[[nodiscard]] int run_zregexparse(shell_state& state, char** argv,
                                  bool (*run)(void*, std::string_view, int&), void* ctx);
// zsh/zpty's `zpty`. `child` runs the command in the new process, and does not
// come back; `fork` starts it.
[[nodiscard]] int run_zpty(shell_state& state, char** argv, pid_t (*fork)(void*),
                           void (*child)(void*, std::string_view), void* ctx);
builtin_result builtin_zselect(shell_state& state, char** argv);
builtin_result builtin_zsystem(shell_state& state, char** argv);
// The C library reads $TZ from the process; a script may have set the shell's.
void use_shell_time_zone(const shell_state& state);
// Whether `name`, a null one included, is a parameter's; said in `who`'s name
// if not.
[[nodiscard]] bool names_parameter(std::string_view who, const char* name);
// The question alone: a name, `name[subscript]` or a positional parameter.
[[nodiscard]] bool is_parameter_place(std::string_view name) noexcept;
// A module builtin's answer in the parameter its caller named - `name` or
// `name[subscript]` - as zsh assigns it: `status`, or the refusal reported.
builtin_result give_scalar(shell_state& state, std::string_view name, std::string_view value,
                           int status = 0);
builtin_result give_array(shell_state& state, std::string_view name,
                          std::span<const std::string_view> values, int status = 0);
builtin_result give_array(shell_state& state, std::string_view name,
                          std::span<const tl::small_string> values, int status = 0);
// `name` becomes a hash of these keys and values, by turns.
builtin_result give_hash(shell_state& state, std::string_view name,
                         std::span<const tl::small_string> pairs, int status = 0);
// zsh's `whence`, `which` and `where`, and its `type`.
builtin_result builtin_whence(shell_state& state, char** argv);
// `alias` and `unalias` in the zsh and lesh presets (builtin_alias.cpp).
// Where zsh's pathdirs finds `name`, a relative pathname with a slash that is
// no file here: below a directory of $path. False with the option off.
[[nodiscard]] bool path_dirs_find(const shell_state& state, std::string_view name, int access_mode,
                                  tl::string& out);
builtin_result zsh_alias(shell_state& state, char** argv);
builtin_result zsh_unalias(shell_state& state, char** argv);
// zsh's `disable` and `enable` (#347), builtin_disable.cpp.
builtin_result builtin_disable(shell_state& state, char** argv);
struct whence_options {
	char mode = '\0';        // v, c, w; d for `command -v`; '\0' plain
	char links = '\0';       // s or S
	bool bodies = false;     // -f
	bool path_only = false;  // -p
	bool all = false;        // -a
	// -m's: the one table to look in, a, r, f, b as `disable` has them or p, the
	// path; '\0' looks in each until it finds one.
	char only = '\0';
	uint32_t indent_spaces = 0;
	std::string_view path{};  // searched instead of $PATH, `command -p`'s
};
builtin_result whence_names(shell_state& state, const whence_options& options, char* const* names);
// `name () { ... }` for `name`'s definition, appended; nothing when there is
// none. The body's list alone, a tab before each line, is `$functions[name]`.
void write_function_text(tl::string& out, const shell_state& state, std::string_view name);
// zsh's quoting for a listed value (quotedzputs): bare when nothing in it is
// special, single quotes otherwise. `typeset -p`'s, and `trap`'s in zsh.
class output_sink;
void put_zsh_quoted(output_sink& out, std::string_view text);
void write_function_body(tl::string& out, const shell_state& state, std::string_view name);

// ---------------------------------------------------------------------------
// The visited directories (#251).
// ---------------------------------------------------------------------------
//
// zoxide's database, kept by the interactive host: `z` asks it for the
// best-ranked directory matching some words, `z -l` lists it, and `leshper
// import zoxide` merges zoxide's own file into it. The fourth console on the
// same terms as the three above - declared here, implemented in `src/ui/` over
// the store (`ui/history/directories.h`), installed by the session with
// `state.set_directory_console(&c)` and read back through
// `state.directories()`, NULL IN EVERY NON-INTERACTIVE SHELL. The visits
// themselves never cross this door: the host scores one at its own command
// boundary when it sees `$PWD` change, so `cd` knows nothing of it.
class directory_console {
public:
	virtual ~directory_console();
	LESH_TL_CLASS_HEAP

	directory_console(const directory_console&) = delete;
	directory_console& operator=(const directory_console&) = delete;

	// zoxide's three answers to `z foo bar`.
	enum class outcome : std::uint8_t {
		found,
		no_match,        // "no match found"
		only_excluded,   // "you are already in the only match"
	};

	// The best-ranked EXISTING directory matching every word (zoxide's rules),
	// other than `exclude` - the current directory - into `out`.
	virtual outcome best(std::span<const std::string_view> words, std::string_view exclude,
	                     tl::small_string& out) = 0;

	// Every existing match, best first, one `zoxide query -ls` line each (the
	// score to one decimal, right-aligned in six columns and clamped to
	// 0..9999, a space, the path), appended to `out`.
	virtual void list(std::span<const std::string_view> words, tl::small_string& out) = 0;

	// `zi`'s three ends (#251).
	enum class pick_outcome : std::uint8_t {
		picked,        // `out` is the directory
		cancelled,     // Esc, Ctrl-G or Ctrl-C: nothing chosen
		no_match,      // nothing to list: zoxide's `--exit-0`, "no match found"
		no_terminal,   // nothing to draw the list on - a forked child, no tty
	};

	// Opens the interactive list of the visited directories, best first, with
	// `words` as its initial query, and waits for the user. The terminal is the
	// host's for the length of the call.
	virtual pick_outcome pick(std::span<const std::string_view> words, tl::small_string& out) = 0;

	// `leshper import zoxide [PATH]`: reads zoxide's database - `PATH`, or
	// where zoxide keeps it when `PATH` is empty - and merges it. True with the
	// one-line summary in `line`, false with the reason in `line`.
	virtual bool import_zoxide(std::string_view path, tl::small_string& line) = 0;

protected:
	directory_console() = default;
};

// `leshper lua check` (#277): the Lua config, dry-run. Implemented in src/ui,
// which can build the scratch shell, editor and prompt engine a check runs
// against; the runtime cannot name any of them.
class lua_console {
public:
	virtual ~lua_console();
	LESH_TL_CLASS_HEAP

	lua_console(const lua_console&) = delete;
	lua_console& operator=(const lua_console&) = delete;

	// Runs `file` - init.lua when empty - against a scratch world and appends
	// the report to `out`: one line of counts, then a line per warning, then
	// the error. 0 clean, 1 with warnings, 2 on an error (the error included:
	// no init.lua, an unreadable file).
	virtual int check(std::string_view file, tl::small_string& out) = 0;

	// `leshper lua reload` (#277): runs init.lua again in the session's own Lua
	// state, committing only if it runs to its end. 0 reloaded, 1 reloaded with
	// warnings, 2 not reloaded; the error, if any, is already on stderr.
	// -1 when this shell has no session config to reload - a script, `-c`.
	virtual int reload() { return -1; }

	// `leshper lua types` (#287): writes the API's LuaLS definitions, and with
	// `luarc` a `.luarc.json` beside init.lua unless there is one. A line per
	// file into `out`; 0, or 1 with the reason in `error`.
	virtual int types(bool luarc, tl::small_string& out, tl::small_string& error) = 0;

	// `leshper convert` (#412): `file`, a zsh or sh config, as an init.lua and
	// the shell files it sources, written into `directory` (the config directory
	// when empty) or, `to_stdout`, into `out`. What became of each line goes into
	// `report`. 0, or 1 with nothing written and the reason in `error`.
	virtual int convert(std::string_view file, std::string_view directory, bool to_stdout,
	                    tl::small_string& out, tl::small_string& report,
	                    tl::small_string& error) = 0;

	// `leshper prompt` (#514): the prompt themes there are, a line each, into `out`.
	virtual void themes(tl::small_string& out) = 0;
	// `leshper prompt NAME`: what the theme `name` draws in the current folder. The
	// prompt of this shell stays as it is. 0, or 1 with the reason in `error`.
	virtual int show_theme(std::string_view name, tl::small_string& out, tl::small_string& error) = 0;

	// `leshper plugins` (#540): the plugins of the user's own that this session's
	// init.lua named, a line each; all about one, or false; and their names with what
	// they wait for, for a Tab. None in a shell without a session config.
	virtual void own_plugins(tl::small_string& out) { (void)out; }
	virtual bool own_plugin(std::string_view name, tl::small_string& out) {
		(void)name;
		(void)out;
		return false;
	}
	virtual void own_plugin_names(tl::vector<tl::small_string>& names, tl::vector<tl::small_string>& details) {
		(void)names;
		(void)details;
	}

protected:
	lua_console() = default;
};

// One verb, sub-verb or option of `leshper`: what runs it, and what its completion
// says about it (#448).
struct leshper_command {
	std::string_view under;        // the words before it: `lua types`, empty for a verb
	std::string_view name;
	std::string_view description;
	std::string_view operand = {}; // the one path it takes, by name
	builtin_result (*run)(shell_state&, char** operands) = nullptr;
	std::string_view action = {};  // the editor's action it queues
};
[[nodiscard]] std::span<const leshper_command> leshper_commands() noexcept;

// ---------------------------------------------------------------------------
// THE EXTENSION BUILTIN TABLE (#165), and the third thing installed console-style.
// ---------------------------------------------------------------------------
//
// THE PROBLEM, once: the two `constexpr` tables above have no runtime
// registration, deliberately - `registry_agrees_with_handlers()` is a
// `static_assert`, and a table something can add to at runtime cannot be
// asserted at compile time. leshnici ships coreutils clones (`ls`, `cat`,
// `head`, `tail`) that want to run IN THIS PROCESS for the same reason `cd`
// does, and `runtime` must not include `leshnici` any more than it may include
// `leshper`.
//
// THE SHAPE IS `binding_console`'s AND `prompt_console`'s, one more time: the
// runtime declares the row, `shell_state` holds a borrowed view of a table, and
// the wiring site that links both halves - `src/main.cpp` - installs it. What is
// different from the two consoles is only that this one is a table of functions
// rather than an interface of verbs, because there is no state on the far side to
// call back into: an extension builtin is handed exactly what a core one is.
//
// SPEC S6'S "one table asserted both ways" STAYS TRUE OF THE CORE, which is the
// property that mattered: `kBuiltinRegistry` and `kBuiltins` are untouched, still
// cross-checked, and still the only answer for every name POSIX names. This is a
// SECOND table, consulted after them and only when `set -o leshnici` is on, whose
// own guard is `set_extension_builtins` refusing any name the core already has.
//
// EVERY EXTENSION BUILTIN IS `builtin_kind::regular`. `ls` failing must never
// end a non-interactive shell, and POSIX 2.14's special set is closed - nothing
// outside it may join. `command -v` reports the bare NAME for one (the shell
// really is what would run), which is what `builtin_report_of` already answers
// for a name it does not know.
//
// `usage` is what `help NAME` writes for the row (#148). The core's answer comes
// from its registry and handler table, and this table has neither, so each row
// carries a function that writes its own - `args::write_usage` over the spec
// beside the utility's definition. Null writes the bare `usage: NAME`.
//
// `write_failure` is the status the utility's external exits with when a write
// fails - here, when SIGPIPE is ignored and its reader is gone (#233): 1 for
// coreutils' cat, head and tail, 2 for ls.
//
// A ROW REGISTERED THROUGH THE ABI (#260, `lesh_builtin_register`) has no `fn`:
// it carries the C function and its userdata instead, and the seam calls that.
// Lua's builtins are such rows, all with the same trampoline, which tells them
// apart by `argv[0]`.
//
// EVERY ONE IS HANDED THE BUILTIN CONTEXT (#433, builtin_context.h): what its
// streams are and where its stdout goes - the capture's string inside a `$( )`
// the shell runs in itself - so it asks the shell, not the kernel, and writes
// where the shell's own builtins write. The shell prepares it; the call passes
// a reference.
enum class waits_for : std::uint8_t {
	nothing,
	standard_input,  // which may be the terminal
	time,            // `tail -f`
};
struct extension_builtin {
	std::string_view name;
	builtin_result (*fn)(shell_state&, const builtin_context&, char**);
	void (*usage)(const args::sink& out) = nullptr;
	int write_failure = 1;
	// The two flags stand here because the four bytes after the int are free.
	// A READER (#433): it changes nothing in the shell - no variable, no
	// directory, no Lua state - and only reads its operands and stdin and
	// writes stdout. `cat`, `head`, `tail` and `ls`. Such a builtin may run in
	// the shell as a pipeline's FIRST stage, streaming into the pipe while the
	// later stages run (run_pipeline_without_fork): a fork would have scoped
	// nothing it does. Never set for a row registered through the ABI.
	bool reader = false;
	// A FUNCTION OF LESH'S OWN (#418, own_functions.h) under a builtin's name:
	// there is nothing to run here, and the first call reads the function in and
	// calls it, as one that `autoload` declared. Until then the row is all there
	// is of it, so a shell that never calls it pays for a line of a table.
	bool own_function = false;
	lesh_builtin_fn abi_fn = nullptr;
	void* userdata = nullptr;
	// What `help NAME` asks of a row registered through the ABI (#422,
	// `lesh_builtin_set_help`); null for none.
	lesh_builtin_help_fn abi_help = nullptr;
	void* help_userdata = nullptr;
	// WHETHER THIS CALL IS THE EXTERNAL'S (#436): grep answers here only what it
	// answers as the grep in PATH does, and the rest is that binary's. True, and
	// the command is what it would be without the row: found in PATH, spawned,
	// with a job of its own. Asked once the words are expanded and before
	// anything is redirected or read, wherever a command is classified by its
	// words, so it must depend on nothing but the shell's state and them, and
	// change nothing. `assignments` are the command's `NAME=value` words as
	// written, not expanded. A question about a NAME - `type`, `command -v` - has
	// no words to ask with and is answered by the row.
	bool (*declines)(const shell_state&, char** argv,
	                 std::span<const std::string_view> assignments) = nullptr;
	// WHETHER THIS CALL MAY SIT THERE until somebody types, or for good: Ctrl-Z
	// has to stop it (#275), and the shell cannot stop itself. At a prompt with
	// job control such a call of a reader runs in a child, a job as the external
	// would be. Asked of the words alone.
	waits_for (*waits)(char** argv) = nullptr;
};

// The row's answer for one call; false for a name with no such row.
// `standard_path`: `command -p`, which names a binary PATH may not lead to.
[[nodiscard]] bool extension_declines(const shell_state& state, char** argv,
                                      std::span<const std::string_view> assignments,
                                      bool standard_path = false);

// Whether `name` is a visible row that says `own_function`.
[[nodiscard]] bool extension_is_own_function(const shell_state& state,
                                             std::string_view name) noexcept;

// The row's `waits` for one call; nothing for a name without one.
[[nodiscard]] waits_for extension_waits(const shell_state& state, char** argv);

// Whether `name` is a visible extension builtin whose row says `reader`.
[[nodiscard]] bool extension_is_reader(const shell_state& state, std::string_view name) noexcept;

// A LESHNICI BUILTIN'S OUTPUT FOUND ITS READER GONE (#233). Each one ends the
// way the external it replaces ends, seen from the shell - status 141 and not a
// word, or, when SIGPIPE is ignored in a way an exec'd utility would inherit,
// `write_failure` and GNU's message once - and that is decided in ONE place, the
// extension seam in `try_run_builtin`, not by each utility.
//
// What a utility owes the seam is this call, on the failure path only: where a
// write to standard output fails with EPIPE, say so instead of reporting, and
// stop. `words` is what GNU 9.12 says for that write - `error writing 'standard
// output'` from head's and tail's fwrite, `write error` from cat's - or null
// for a reader found gone WITHOUT a write (`tail -f`'s poll), which GNU never
// reports. A failure the utility did not notice itself - stdio that kept the
// bytes for a flush - the seam finds on its own flush and words `write error`,
// which is GNU's for that path in all four.
void note_broken_pipe(const char* words) noexcept;
// Whether this invocation has already noted it: a utility that walks several
// operands asks before the next one, because the external would be dead.
[[nodiscard]] bool broken_pipe_noted() noexcept;
// went_to_a_job, and no operand after this one is opened (#484).
void reader_went_to_a_job() noexcept;
// Whether an extension builtin is running, and called this one: Lua's
// `lesh.cmd`, or a function a module registered.
[[nodiscard]] bool nested_in_extension() noexcept;

// The two registry questions that have to be asked of a SHELL rather than of
// the tables.
//
// `builtin_home_of` and `builtin_report_of` need no such form: an extension
// builtin is implemented in a table of functions and reported by its own name,
// which is exactly what both already answer for a name they do not find.
//
// Each has a state-free form above that answers for the core alone; these
// consult the extension table as well, and only when `set -o leshnici` is on. The
// two forms are deliberately both present rather than one replacing the other:
// the core answer is a property of the program - which is what the registry
// tests and the `static_assert` are about - and the visible answer is a property
// of one shell at one moment, which is what the command search needs.
//
// THE COMMAND SEARCH MUST USE THESE. `classify_builtin(name)` alone would send
// `ls` to PATH while `try_run_builtin` ran the extension for it, and a lookup
// that disagrees with the dispatch is exactly #35 in a new table.
[[nodiscard]] builtin_kind classify_builtin(const shell_state& state,
                                            std::string_view name) noexcept;
[[nodiscard]] bool builtin_has_handler(const shell_state& state,
                                       std::string_view name) noexcept;

// Which of the builtins `builtin_home::executor` marks a name is.
enum class executor_builtin : std::uint8_t {
	none,
	exec,
	command,
	eval,
	dot,
	wait,
	mapfile,
	zregexparse,
	zpty,
	disown,
	jobs,
	fg,
	bg,
	fc,
	emulate,
	autoload,
	functions,
};

// THE COMMAND SEARCH'S ONE LOOKUP (#326). Everything the dispatch asks of a
// builtin - its kind, whether it writes, which executor builtin it is and which
// handler runs it - read off one registry row, once per command. The search
// asked classify_builtin up to four times per command, builtin_output_of once
// more and try_run_builtin's table once again, and compared the name against
// the executor's six builtins by string on the way past.
//
// An EXTENSION builtin is recorded as one and found again when it runs: its
// row lives in a table that a running builtin may rebuild, so nothing here
// points into it (see run_extension, #313).
struct builtin_lookup {
	static constexpr std::uint8_t kNoHandler = 0xFF;
	builtin_kind kind = builtin_kind::none;
	builtin_output output = builtin_output::writes;
	executor_builtin in_executor = executor_builtin::none;
	bool extension = false;
	std::uint8_t handler = kNoHandler;  // the row of builtins.cpp's handler table
};
[[nodiscard]] builtin_lookup find_builtin(const shell_state& state,
                                          std::string_view name) noexcept;

// Where a utility's OPERANDS begin, having discarded a leading `--`.
//
// POSIX XCU 1.4 Utility Description Defaults: a standard utility that accepts
// operands and no options "shall recognize `--` as a first argument to be
// discarded". `break`, `continue`, `.`, `eval`, `exit` and `return` are every one
// of that shape, and every one of them read argv[1] as its operand directly - so
// `return -- 56` returned 0, `exit -- 56` exited 0, and `eval -- 'echo foo'`
// looked for a command named `--`.
//
// ONE reading, not a sixth copy: `exec` (#31), `trap` (#33), `command` (#31),
// `read`, `export`, `readonly` and `unset` each grew their own, and seven
// readings of the same two bytes is how one of them comes to disagree with the
// rest - the drift the builtin registry exists to prevent (#35).
//
// dash rejects all four of these - `dash -c 'exit -- 56'` says
// `exit: Illegal number: --` - and fails 'separator preceding operand' in
// return-p.tst, exit-p.tst and eval-p.tst for it. Divergence from the reference
// shell recorded rather than copied, exactly as for `exec --`: dash is behind the
// standard here.
//
// A ZERO-ROW SPEC DOES NOT REPLACE THIS, which #148 phase 2 assumed it would and
// measurement refuted. A spec with no rows gives `--` and the lone `-` for free,
// but it also REFUSES every other option word - `-1` is a well-formed option
// group whose letter no row matches - and that is precisely what these utilities
// must not do. POSIX XCU 1.4 gives a utility with no options exactly one rule
// about a leading hyphen, and it is this one; everything else is an operand.
// Measured at 634e4c8, with what a zero-row spec would have answered:
//
//     exit -1        lesh 255   bash 255   zsh 255   (dash refuses)   -> would be
//                    `exit: Illegal option -1`, breaking three shells' agreement
//     return -1      lesh -1    bash 255   zsh -1    (dash refuses)   -> the same
//     eval -x echo   lesh/dash/zsh run it and report `-x: not found`  -> the same
//
// So `exit`, `return`, `break`, `continue`, `shift`, `eval`, `.`, `wait` and
// `alias` keep this reading, and it is the RIGHT one for them rather than a
// leftover. zsh spells the same exemption as BINF_SKIPINVALID on its table row;
// growing the parser a flag for it would be bending the grammar to fit nine
// utilities that POSIX says have no grammar to fit.
[[nodiscard]] constexpr size_t first_operand(char* const* argv) noexcept {
	return argv[1] != nullptr && std::string_view{argv[1]} == "--" ? 2 : 1;
}

// zsh ends a builtin's options at a lone `-` as at `--` (#347), and so do the
// lesh and zsh presets. Not for a builtin without options (`wait`, `return`,
// `eval`), nor for `cd`, `pushd`, `popd`, `kill`, `trap` and `ulimit`, which
// read `-` themselves. `args::parse` takes the same rule as its last argument;
// these two are for the loops of a builtin's own.
[[nodiscard]] inline bool ends_options(const shell_state& state, const char* word) noexcept {
	return word[0] == '-' &&
	       ((word[1] == '-' && word[2] == '\0') || (word[1] == '\0' && state.like_zsh()));
}
[[nodiscard]] inline bool is_option_word(const shell_state& state, const char* word) noexcept {
	return word != nullptr && word[0] == '-' && (word[1] != '\0' || state.like_zsh());
}

// A NUMERIC OPERAND A BUILTIN WILL NOT TAKE. Reports it and answers the status to
// return - 2, as for any other builtin's usage error, and what dash answers for
// all four of the sites that use it. `exit`, `shift` and `return` are SPECIAL, so
// the executor turns that into an exit for a non-interactive shell, which is what
// dash does too; `wait` is regular and merely reports.
//
// ONE WORDING for the four, because four wordings for one refusal is how four
// calls to `std::atoi` came to answer four different ways to begin with. The sh
// and bash presets use dash's and bash's words; the rest tell the two failures
// of numeric_parse apart.
[[nodiscard]] int report_bad_number(const shell_state& state, std::string_view builtin,
                                    std::string_view operand, numeric_parse why);

// argv is NUL-terminated, as for exec. Returns false when the name is not
// implemented HERE - either it is no builtin at all, or the registry says the
// executor owns it. Either way the caller must not treat the call as having run:
// the false return was discarded with a `(void)`, and that is why an
// unimplemented `test` reported success (#35).
//
// `demoted` is the caller's `command` prefix. POSIX XCU `command` says that when
// the name is a special builtin "the special properties in XCU 2.14 shall not
// occur", and 2.14 names exactly two - the abort and the persisting assignment.
// The executor demoted the assignment and the redirection failure and could not
// demote the status, because this function was handed nothing but shell state and
// argv, so `command set -Z` still ended the shell where dash and bash report and
// carry on. Not defaulted: the two call sites both have a `command` prefix to
// hand, and a default would let a third forget to pass it (#66).
[[nodiscard]] bool try_run_builtin(shell_state& state, char** argv, builtin_result& out,
                                   bool demoted);
// The same, for a name the caller has already looked up (#326): `found` is
// find_builtin's answer for argv[0].
[[nodiscard]] bool run_builtin(shell_state& state, const builtin_lookup& found, char** argv,
                               builtin_result& out, bool demoted);

// Whether the handler table has an entry for this name, WITHOUT running it.
//
// The runtime half of the registry guard: a test can ask what the dispatch would
// do for every registered name, which calling them would not allow - `read` with
// no arguments blocks on standard input and `cd` would move the test process.
[[nodiscard]] bool builtin_has_handler(std::string_view name) noexcept;

// Where the registry says this name is implemented. `builtin_home::table` for a
// name that is not a builtin at all - the caller has classify_builtin for that
// question, and this one only says "not the executor's".
[[nodiscard]] builtin_home builtin_home_of(std::string_view name) noexcept;

// Prints `name='value'`, the form POSIX gives an alias definition: quoted so the
// shell reads it back as exactly these bytes. `alias` lists with it and
// `command -v` describes with it, because POSIX writes an alias as a command line
// that re-creates it - `eval "$(command -v abc)"` has to define the same alias.
// Under the zsh and lesh presets the value is quoted as zsh quotes it, only
// when it must (`rd=rmdir`, `md='mkdir -p'`, #415); dash and bash quote every
// value, and so do the sh, ksh and bash presets.
void print_alias(const shell_state& state, std::string_view name, std::string_view value);

// How `command -v` must write this builtin's name. `builtin_report::name` for a
// name that is not a builtin at all, which no caller asks about: classify_builtin
// answers that question first.
[[nodiscard]] builtin_report builtin_report_of(std::string_view name) noexcept;

// Whether this builtin may write standard output. `writes` for a name the core
// registry does not hold: an extension builtin (`ls`, `cat`) writes, and a wrong
// `writes` costs a flush where a wrong `silent` loses output.
[[nodiscard]] builtin_output builtin_output_of(std::string_view name) noexcept;

// The file a test's operand names: false when there is none. `/dev/fd/N` is
// asked of the descriptor, as zsh asks it: macOS fails a stat of that
// name, N open, while another process looks the same one up (#497).
[[nodiscard]] bool stat_device_operand(const char* path, struct stat& into) noexcept;
[[nodiscard]] inline bool stat_operand(const char* path, struct stat& into) noexcept {
	if (path[0] == '/' && path[1] == 'd') [[unlikely]]
		return stat_device_operand(path, into);
	return ::stat(path, &into) == 0;
}

} // namespace lesh::runtime
