#pragma once

#include "runtime/shell_state.h"

#include <array>
#include <cstdint>
#include <string_view>
#include <optional>
#include <utility>
#include "leshtl/vector.h"

namespace lesh::runtime {

// How lesh was invoked. See issue #33.
//
// This exists as its own component because it was a silent gate on more than
// three thousand conformance assertions. POSIX XCU gives `sh` three invocation
// forms, and every one of them admits the whole `set` option list on the command
// line, in BOTH polarities: `-x` turns an option on, `+x` turns it off. lesh
// knew only `-i`, `-c` and `-s`, so the yash signal suite - which runs the shell
// under test as `sh +i +m` - got "cannot open +i" and exit 127 before reading a
// byte of any test. Twenty files, 180 assertions each, failing for a reason that
// had nothing to do with signals.
//
// Being a seam rather than a loop inside main() is the point: main() is not
// testable, and this was worth a unit test per invocation form.
struct invocation {
	// -c: the string to run instead of reading input.
	const char* command_string = nullptr;
	// The command_file operand, when there is one and -c was not given.
	const char* script_path = nullptr;
	// $0. With -c this is the operand AFTER the command string, which is what
	// POSIX calls command_name; otherwise it is the script's pathname. When no
	// operand names it, argv[0] - exactly as spelled, symlink included, which is
	// what every reference shell reports. Never null for a real argv.
	const char* command_name = nullptr;
	// argv index of $1. Equal to argc when there are no positional parameters.
	int first_argument = 0;
	// -s: read from standard input even though operands were given.
	bool read_stdin = false;
	// -i / +i. Unset when neither appeared, because then POSIX decides
	// interactiveness from isatty rather than from the command line, and this
	// parser must not pretend to know.
	std::optional<bool> interactive;
	// `-o leshnici` / `+o leshnici`, and unset when neither appeared (#165).
	//
	// The SAME tri-state `interactive` above needs, for the same reason: the
	// option's default is "on iff this shell is interactive", which is a question
	// this parser cannot answer and main() can. A plain bool would make the two
	// indistinguishable, so `lesh -o leshnici script.sh` would be silently undone
	// by the default main() writes afterwards.
	//
	// Not derived from the two-seed probe that answers `interactive`: that probe
	// copies the whole option struct across on every `-o` occurrence, so any OTHER
	// `-o` word would make this look like it had been named. The `-o` branch
	// records it directly instead.
	std::optional<bool> leshnici;
	// `-o zsh` / `+o zsh`: not an option since #329 but the presets, `emulate
	// zsh` and `emulate sh`, applied over the starting preset and before the
	// options the command line names.
	std::optional<bool> zsh;
	// `--emulate NAME` (#286), zsh's: the shell to emulate, read as `emulate`
	// reads a name. Only as the very first argument, as in zsh.
	std::optional<emulation> emulate;
	// WHICH OF `options` THE COMMAND LINE WROTE, one bit per row of
	// shell_state::option_table() (#329). main() installs the preset first and
	// then only these, so `lesh --emulate csh` keeps csh's nounset and a
	// plain `lesh` keeps the lesh preset's notify.
	uint32_t options_named = 0;
	// `-o NAME` for a name only the zsh option table knows (#319 item 8:
	// `lesh -o shwordsplit`), as rows of zsh_opt::at and the value asked
	// for, in command-line order. Applied after `options_named`.
	lesh::tl::vector<std::pair<uint16_t, bool>> zsh_options;
	// Whether `-o vi`, `-o emacs` or either's `+o` was named (#262): if not, an
	// interactive shell starts in emacs, as bash and zsh do.
	bool editing_mode_named = false;
	shell_state::options options{};
	// THE BASH PRESET'S OWN COMMAND LINE (#469), read as bash reads it when the
	// name the shell was started as, or `--emulate`, says bash; empty and false
	// under every other preset. Its `set -o` options by name and its shopt
	// options (`-O NAME`), in the order given, applied by apply_bash_options
	// once the preset is installed.
	struct named_option {
		std::string_view name;
		bool shopt;
		bool on;
	};
	lesh::tl::vector<named_option> bash_options;
	// `-o`, `+o`, `-O` or `+O` with no name after it: list and exit.
	enum class listing : uint8_t { none, options, reusable_options, shopt, reusable_shopt };
	listing list = listing::none;
	bool help = false;                  // --help
	bool login = false;                 // -l, --login
	bool no_profile = false;            // --noprofile
	bool no_rc = false;                 // --norc, and zsh's -f
	const char* rc_file = nullptr;      // --rcfile FILE, --init-file FILE
	// Non-null when the invocation cannot be honoured. The caller reports it and
	// exits; a shell that cannot parse its own command line must not guess.
	const char* error = nullptr;
	// The offending word, when `error` names one.
	const char* error_operand = nullptr;
	// The exit status for `error`. 2 is POSIX's usage error; zsh's own
	// `--emulate` errors exit 1 and print no usage line, as zsh does.
	int error_status = 2;
};

[[nodiscard]] invocation parse_invocation(int argc, char** argv);

// zsh's reading of the name it was started as: the basename, a login
// shell's `-` dropped, then read as `emulate` reads a name (#329, D3):
// `sh`, `dash`, `bash`, `ksh`, `csh` and `zsh` each select their preset,
// and `lesh` - or anything unknown - the lesh preset.
[[nodiscard]] emulation started_as(const char* argv0) noexcept;

// `bash_options` and `list` on a state whose preset is installed. False with
// the error reported when one of them cannot be honoured.
[[nodiscard]] bool apply_bash_options(shell_state& state, const invocation& inv);
void list_for_invocation(const shell_state& state, invocation::listing what);

// THE INTERACTIVE DEFAULTS (#415): what an interactive shell in the lesh
// preset turns on before init.lua and the rc run, which may turn any of them
// off. A script, `-c` and the other presets keep zsh's defaults, all off.
inline constexpr std::array<std::string_view, 4> kInteractiveDefaults = {
	"autocd", "autopushd", "pushdignoredups", "pushdminus"};
// Turns each on, except one `named` (the command line's zsh options) already
// set either way.
void apply_interactive_defaults(shell_state& state,
                                const lesh::tl::vector<std::pair<uint16_t, bool>>& named);

} // namespace lesh::runtime
