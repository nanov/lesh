#pragma once

#include "runtime/shell_state.h"
#include "substrate/args.h"
#include "syntax/ast.h"
#include "syntax/source_map.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace lesh::runtime {

// EVERY RUNTIME DIAGNOSTIC THE SHELL PRINTS. Decided on #61, built on #76.
//
//     n.sh:3:1: nosuchcmd: not found (via alias a → b)
//
// THE FIELD, MEASURED at b662b5c, for a command not found on line 3 of a script:
//
//     dash  n.sh: 3: nosuchcmd: not found
//     zsh   n.sh:3: command not found: nosuchcmd
//     bash  n.sh: line 3: nosuchcmd: command not found
//     lesh  lesh: nosuchcmd: No such file or directory   <- its own name, no position
//
// dash and zsh already agree on the two things that matter: the INVOCATION LINE,
// and the EXPANDED command name. Through a nested alias (`alias a=b; alias
// b=nosuchcmd`) both still say `nosuchcmd` and both still say line 3. bash is not
// a data point there - it does not expand aliases in scripts at all.
//
// THE COLUMN AND THE CHAIN ARE LESH'S ADDITION, and no shell reports either. It
// can because ast.h:23 says it can: lesh keeps source offsets specifically so it
// can map its tree back to what the user typed, which is the deliberate
// difference from zsh's `struct eprog`. The chain comes from walking #40's region
// stack - see tree::invocation_of.
//
// WHICH FILE. `$0`, which #43 made follow argv[0]. Measured, again rather than
// guessed:
//
//     script    dash/bash/zsh all print the script path AS GIVEN, relative or not
//     -c        dash `/bin/dash`, bash `/bin/bash`, zsh `zsh`  - $0 in dash and bash
//     stdin     dash `/bin/dash`, bash `/bin/bash`, zsh omits the position entirely
//
// So `$0` answers all three for two of the three shells, and it is the only rule
// that needs no special case. #43 deliberately left this prefix alone, saying the
// runtime case was undecided; this is the ticket that decides it.
//
// A FREE FUNCTION OVER A BOUND STATE, rather than a shell_state parameter. Three
// reasons, and none of them is that passing one would be tedious:
//
//   - WHERE THE SHELL IS is a property of the PROCESS, not of an object one
//     caller happens to hold. There is one shell per process and it is at one
//     place at a time, which is the same fact signals.cpp's `g_pending` records
//     about a pending signal.
//   - exec_or_die runs in a FORKED CHILD, after the point where anything can be
//     handed to it, and its diagnostic is the single most important one the shell
//     prints. A binding is inherited across fork; an argument would have to be
//     computed BEFORE it, which means scanning for a line number on every
//     external command that is about to succeed.
//   - the expander holds a `parameter_source`, not a shell_state. Threading state
//     through would widen that interface for the sake of a diagnostic - the exact
//     coupling #11 broke on purpose.
//
// Header-only because CMakeLists.txt lists sources explicitly and this ticket
// does not own it. There is nothing here that wants a translation unit.

// The state a diagnostic positions itself from. shell_state's constructor binds
// it and its destructor unbinds it; nothing else should touch it.
inline const shell_state* g_diagnostic_state = nullptr;

inline void bind_diagnostics(const shell_state* state) noexcept {
	g_diagnostic_state = state;
}

// UNBINDS ONLY ITSELF. Unit tests build several shell_states in nested scopes,
// and one going out of scope must not silently disarm the diagnostics of another
// that is still running.
inline void unbind_diagnostics(const shell_state* state) noexcept {
	if (g_diagnostic_state == state)
		g_diagnostic_state = nullptr;
}

// `file:line:col: `, or `$0: ` when no command is running - startup, or a
// complaint about the shell's own command line, neither of which has a line.
//
// Exposed for a caller that has to write its message some other way; every
// ordinary one goes through report() below.
// Told before a complaint is written, while a hook of the line editor runs with
// the line on the screen (#488); null otherwise.
inline void (*g_before_diagnostic)(void*) = nullptr;
inline void* g_before_diagnostic_data = nullptr;

inline void write_diagnostic_prefix(std::FILE* out) {
	if (g_before_diagnostic != nullptr) [[unlikely]]
		g_before_diagnostic(g_before_diagnostic_data);
	const shell_state* state = g_diagnostic_state;
	if (state == nullptr) {
		// Before a shell exists at all. Only the harness and a test can see this.
		std::fputs("lesh: ", out);
		return;
	}
	const std::string_view name = state->origin_file();
	const syntax::source_position at = state->where();
	if (at.line == 0) {
		std::fprintf(out, "%.*s: ", static_cast<int>(name.size()), name.data());
		return;
	}
	std::fprintf(out, "%.*s:%u:%u: ", static_cast<int>(name.size()), name.data(),
	             at.line, at.column);
}

// The aliases the running command was reached through, as ` (via alias a → b)`,
// or nothing when it was typed as it stands.
//
// AFTER the message rather than inside the prefix: the prefix is a position, and
// `n.sh:3:1:` has to stay the shape an editor can jump to. What the chain adds is
// an answer to "the script says `a`, why does this say `nosuchcmd`?" - which is
// only a question once the message has been read.
inline void write_alias_chain(std::FILE* out) {
	const shell_state* state = g_diagnostic_state;
	if (state == nullptr)
		return;
	syntax::invocation_site site;
	(void)state->where(&site);
	if (site.depth == 0)
		return;
	std::fputs(" (via alias ", out);
	for (uint32_t i = 0; i < site.depth; ++i) {
		if (i != 0)
			std::fputs(" → ", out);
		std::fprintf(out, "%.*s", static_cast<int>(site.chain[i].size()),
		             site.chain[i].data());
	}
	std::fputc(')', out);
}

inline void vreport(const char* fmt, std::va_list args) {
	write_diagnostic_prefix(stderr);
	std::vfprintf(stderr, fmt, args);
	write_alias_chain(stderr);
	std::fputc('\n', stderr);
}

// The message, positioned. `fmt` carries NO TRAILING NEWLINE: the alias chain
// goes after it and the newline after that.
//
// ZSH'S PREFIX, for the diagnostics zshdiagnostics words as zsh does (#285
// follow-up). zsh 5.9's zwarning: its `scriptname`, then the command when there
// is one, then the line - `ro.zsh:3:`, `(eval):local:1:`, `f:2:`,
// `fn:typeset:` - and no line when it is 0, which it is for a function
// called on the line it was defined on. A shell that reads its commands from
// standard input, a prompt above all, prints `$0:` and no line outside any
// function and sourced file, an `eval` there included (SHINSTDIN). No column,
// and no alias chain: zsh has neither.
inline void write_zsh_prefix(std::FILE* out, std::string_view cmd) {
	if (g_before_diagnostic != nullptr) [[unlikely]]
		g_before_diagnostic(g_before_diagnostic_data);
	const shell_state* state = g_diagnostic_state;
	if (state == nullptr) {
		std::fputs("lesh: ", out);
		return;
	}
	const bool positioned = !state->reads_commands_from_stdin() || state->scope_level() > 0 ||
	                        state->in_sourced_file();
	const shell_state::call_frame& frame = state->naming_frame();
	const std::string_view name =
		frame.name.empty() || !positioned ? state->zsh_origin_file() : frame.name;
	if (positioned || cmd.empty())
		std::fprintf(out, "%.*s:", static_cast<int>(name.size()), name.data());
	if (!cmd.empty())
		std::fprintf(out, "%.*s:", static_cast<int>(cmd.size()), cmd.data());
	// In a trap, and in an `eval` without evallineno, the line it came from.
	const uint32_t at = state->where().line;
	const uint32_t line = state->lineno_is_pinned() ? state->lineno()
	                      : at > frame.line_base    ? at - frame.line_base : 0;
	if (positioned && line != 0)
		std::fprintf(out, "%u: ", line);
	else
		std::fputc(' ', out);
}

// A message as zsh writes it: what the terminal would act on stands as `^M`, `\n`
// or `\M-i`, as in `${(V)x}`. expander.cpp.
void write_visible(std::FILE* out, std::string_view text);
__attribute__((format(printf, 2, 0)))
void write_visible(std::FILE* out, const char* fmt, std::va_list args);

// A diagnostic worded as zsh words it: `report`'s twin under zshdiagnostics (#329).
// `cmd` is the builtin zsh names, or empty for none.
__attribute__((format(printf, 2, 3)))
inline void report_zsh(std::string_view cmd, const char* fmt, ...) {
	write_zsh_prefix(stderr, cmd);
	std::va_list args;
	va_start(args, fmt);
	write_visible(stderr, fmt, args);
	va_end(args);
	std::fputc('\n', stderr);
}

// zsh's words for a failed system call: strerror with its first letter
// lowered, then what it failed on - `(eval):cd:4: no such file or directory: x`.
inline void report_zsh_errno(std::string_view cmd, int error, std::string_view subject) {
	const char* reason = std::strerror(error);
	const char first = reason[0] >= 'A' && reason[0] <= 'Z'
	                       ? static_cast<char>(reason[0] - 'A' + 'a')
	                       : reason[0];
	report_zsh(cmd, "%c%s: %.*s", first, first == '\0' ? "" : reason + 1,
	           static_cast<int>(subject.size()), subject.data());
}

// The other order: what failed, then zsh's lowered strerror -
// `(eval):2: write error: bad file descriptor`.
inline void report_zsh_reason(std::string_view cmd, std::string_view what, int error) {
	const char* reason = std::strerror(error);
	const char first = reason[0] >= 'A' && reason[0] <= 'Z'
	                       ? static_cast<char>(reason[0] - 'A' + 'a')
	                       : reason[0];
	report_zsh(cmd, "%.*s: %c%s", static_cast<int>(what.size()), what.data(), first,
	           first == '\0' ? "" : reason + 1);
}

// The format attribute is not decoration. Every diagnostic in the shell was moved
// here mechanically from a `std::fprintf(stderr, "lesh: ...")`, and it is what
// makes the compiler re-check all of them rather than the reader.
__attribute__((format(printf, 1, 2)))
inline void report(const char* fmt, ...) {
	std::va_list args;
	va_start(args, fmt);
	vreport(fmt, args);
	va_end(args);
}

// THE ONE USAGE DIAGNOSTIC, for every utility that parses through lesh::args
// (#148). Thirteen hand-rolled loops produced seven different wordings for the
// same mistake; this is the wording, in one place, and the status with it.
//
// THE WORDING IS DASH'S, and it is kept rather than improved. The research note
// (S3) measured what the conformance corpus actually asserts: stderr non-empty
// (124 times) and a non-zero status (110 times), never the text. So the text was
// free to change and is deliberately not changing - `cd: Illegal option -x` is
// what this tree already printed, and a diagnostic that moves for no reason
// costs a reader their memory of it. `option requires an argument -c` is
// getopts' existing wording, carried over for the same reason.
//
// STATUS 2, because that is what a builtin's usage error is here today, and
// POSIX only requires "greater than zero".
//
// EXCEPT FOR A NUMBER, WHICH IS 1 (#178). `head -n 99999999999999999999` and
// `head -n abc` are not usage errors in coreutils - `head -x` is, and exits
// through `usage()`, while a number it cannot read exits through `xdectoumax`
// with EXIT_FAILURE and a wording of its own. A script that tells the two apart
// gets the same two answers here as it gets from `/usr/bin/head`, which is the
// whole reason `args::error_kind` grew a third failure rather than reusing
// `invalid_argument`.
//
// AN OPTION IS NAMED BY ITS LETTER, OR BY ITS LONG NAME WHEN IT HAS NO LETTER
// (#219). `ls --format=bogus` is a row coreutils declares long-only, so there is
// no `-f` to blame and `error` carries the name instead; the wording is the same
// sentence with `--format` where `-f` would be. An UNRECOGNISED long name has
// neither - no row matched, so there is nothing to name - and drops the option
// from the wording altogether, which is the line this already had.
[[nodiscard]] inline int report_option_error(std::string_view name, args::error err,
                                             bool coreutils = false) {
	const int width = static_cast<int>(name.size());
	const bool named = err.letter == '\0' && err.name != nullptr;
	// zsh's words and its 1; a leshnici utility keeps coreutils'.
	if (!coreutils && err.letter != '\0' && g_diagnostic_state != nullptr &&
	    g_diagnostic_state->opts().on(zsh_opt::opt::zshdiagnostics)) {
		if (err.kind == args::error_kind::unknown_option) {
			report_zsh(name, "bad option: -%c", err.letter);
			return 1;
		}
		if (err.kind == args::error_kind::missing_argument) {
			report_zsh(name, "argument expected: -%c", err.letter);
			return 1;
		}
	}
	switch (err.kind) {
	case args::error_kind::unknown_option:
		if (named)
			report("%.*s: Illegal option --%s", width, name.data(), err.name);
		else if (err.letter == '\0')
			report("%.*s: Illegal option", width, name.data());
		else
			report("%.*s: Illegal option -%c", width, name.data(), err.letter);
		break;
	case args::error_kind::missing_argument:
		if (named)
			report("%.*s: option requires an argument --%s", width, name.data(), err.name);
		else
			report("%.*s: option requires an argument -%c", width, name.data(), err.letter);
		break;
	case args::error_kind::invalid_argument:
		if (named)
			report("%.*s: invalid argument to option --%s", width, name.data(), err.name);
		else
			report("%.*s: invalid argument to option -%c", width, name.data(), err.letter);
		break;
	case args::error_kind::invalid_number:
		if (named)
			report("%.*s: invalid number to option --%s", width, name.data(), err.name);
		else
			report("%.*s: invalid number to option -%c", width, name.data(), err.letter);
		return 1;
	case args::error_kind::none:
		break;
	}
	return 2;
}

} // namespace lesh::runtime
