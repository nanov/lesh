#include "runtime/invocation.h"

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/option_word.h"
#include "runtime/output_sink.h"
#include "runtime/shopt.h"

#include <cstring>
#include <string_view>

namespace lesh::runtime {

namespace {

// The shell's own command line, as a table (#148).
//
// It reads the SAME option letters `set` does, from the same
// shell_state::option_table(), because POSIX gives them the same set and two
// tables would drift - `sh -m` and `set -m` disagreeing about which letters exist
// is the failure this arrangement exists to prevent. What is here and not in
// `set` is the three letters that belong to an INVOCATION rather than to a
// running shell: `-c`, `-i` and `-s`.
struct invocation_scan : shell_state::options {
	std::string_view name{};      // -o NAME
	bool command_string = false;  // -c
	bool interactive = false;     // -i / +i
	bool read_stdin = false;      // -s / +s
	bool login = false;           // -l / +l, dash's
};

// `shell_option<&shell_state::options::trace>` - the same trick `set`'s table
// uses, and for the same reason: a row must bind the struct the spec names, and
// `&shell_state::options::trace` has type `bool options::*` however it is spelled.
template <bool shell_state::options::*Member>
inline constexpr auto shell_option =
	args::field<static_cast<bool invocation_scan::*>(Member)>;

constexpr auto kInvocation = args::spec<invocation_scan>(
	args::option{'a', shell_option<&shell_state::options::all_export>, args::toggle}
		.help("export every name that is assigned"),
	args::option{'b', shell_option<&shell_state::options::notify>, args::toggle}
		.help("report terminated background jobs at once (recorded, inert)"),
	args::option{'C', shell_option<&shell_state::options::no_clobber>, args::toggle}
		.help("refuse to truncate an existing file with >"),
	args::option{'e', shell_option<&shell_state::options::exit_on_error>, args::toggle}
		.help("exit when a command fails"),
	args::option{'f', shell_option<&shell_state::options::no_glob>, args::toggle}
		.help("disable pathname expansion"),
	args::option{'h', shell_option<&shell_state::options::hash_all>, args::toggle}
		.help("hash commands as functions are defined (recorded, inert)"),
	args::option{'m', shell_option<&shell_state::options::monitor>, args::toggle}
		.help("job control (recorded, inert)"),
	args::option{'n', shell_option<&shell_state::options::no_exec>, args::toggle}
		.help("read commands without executing them"),
	args::option{'u', shell_option<&shell_state::options::error_on_unset>, args::toggle}
		.help("treat an unset parameter as an error"),
	args::option{'v', shell_option<&shell_state::options::verbose>, args::toggle}
		.help("echo input lines as they are read"),
	args::option{'x', shell_option<&shell_state::options::trace>, args::toggle}
		.help("trace commands as they are executed"),
	// POSIX spells the command string `-c`; every shell takes `+c` for it too,
	// and the parser below turns that into `-c`.
	args::option{'c', args::field<&invocation_scan::command_string>}
		.help("read the commands from the first operand"),
	args::option{'i', args::field<&invocation_scan::interactive>, args::toggle}
		.help("run interactively"),
	args::option{'l', args::field<&invocation_scan::login>, args::toggle}
		.help("read the login files first"),
	args::option{'s', args::field<&invocation_scan::read_stdin>, args::toggle}
		.help("read the commands from standard input"),
	args::option{'o', args::field<&invocation_scan::name>, args::value("NAME")}
		.plus_sigil()
		.help("set the option NAME names"));

// bash's long options, which come before every letter.
enum class long_option : uint8_t {
	help, login, no_editing, no_profile, no_rc, rc_file, verbose, posix, lacking
};
struct long_row {
	std::string_view name;
	long_option what;
};
constexpr std::array<long_row, 15> kBashLong = {{
	{"help", long_option::help}, {"login", long_option::login},
	{"noediting", long_option::no_editing}, {"noprofile", long_option::no_profile},
	{"norc", long_option::no_rc}, {"rcfile", long_option::rc_file},
	{"init-file", long_option::rc_file}, {"verbose", long_option::verbose},
	{"posix", long_option::posix}, {"debug", long_option::lacking},
	{"debugger", long_option::lacking}, {"dump-strings", long_option::lacking},
	{"dump-po-strings", long_option::lacking}, {"pretty-print", long_option::lacking},
	{"restricted", long_option::lacking},
}};

// The options of a bash command line, from argv[at] on: the index of the first
// operand. bash's own rules, which are not the table's: a cluster may hold
// several `o` and `O`, each taking the next unread word, and `-o` with nothing
// after it lists.
int parse_bash_options(int at, int argc, char** argv, invocation& inv, bool& command_string) {
	const auto fail = [&](const char* why, const char* operand) {
		inv.error = why;
		inv.error_operand = operand;
		return argc;
	};
	for (; at < argc && argv[at][0] == '-' && argv[at][1] == '-' && argv[at][2] != '\0'; ++at) {
		const std::string_view word{argv[at] + 2};
		const long_row* found = nullptr;
		for (const long_row& row : kBashLong)
			if (row.name == word)
				found = &row;
		if (word == "emulate") {
			inv.error_status = 1;
			return fail("--emulate: must precede other options", nullptr);
		}
		if (found == nullptr)
			return fail("invalid option", argv[at]);
		switch (found->what) {
			case long_option::help: inv.help = true; break;
			case long_option::login: inv.login = true; break;
			case long_option::no_editing: break;  // no readline to turn off
			case long_option::no_profile: inv.no_profile = true; break;
			case long_option::no_rc: inv.no_rc = true; break;
			case long_option::rc_file:
				if (++at >= argc)
					return fail("option requires an argument", argv[at - 1]);
				inv.rc_file = argv[at];
				break;
			case long_option::verbose: inv.bash_options.push_back({"verbose", false, true}); break;
			case long_option::posix: inv.bash_options.push_back({"posix", false, true}); break;
			case long_option::lacking: return fail("option not supported", argv[at]);
		}
	}
	while (at < argc && (argv[at][0] == '-' || argv[at][0] == '+')) {
		const char* const word = argv[at];
		const bool on = word[0] == '-';
		int next = at + 1;
		if (on && (word[1] == '\0' || (word[1] == '-' && word[2] == '\0')))
			return next;
		for (const char* letter = word + 1; *letter != '\0'; ++letter) {
			switch (*letter) {
				case 'c': command_string = true; break;
				case 'i': inv.interactive = on; break;
				case 'l': inv.login = true; break;
				case 's': inv.read_stdin = true; break;
				case 'o':
					if (next >= argc) {
						inv.list = on ? invocation::listing::options : invocation::listing::reusable_options;
						break;
					}
					{
						const std::string_view name{argv[next++]};
						bool enable = on;
						if (name == "vi" || name == "emacs")
							inv.editing_mode_named = true;
						if (name == "leshnici")
							inv.leshnici = on;
						if (name == "zsh")
							inv.zsh = on;
						else if (!is_bash_option_name(name) &&
						         !shell_state::apply_option_name(inv.options, name, on) &&
						         option_row_named(name, enable) < 0)
							return fail("invalid option name", argv[next - 1]);
						else
							inv.bash_options.push_back({name, false, on});
					}
					break;
				case 'O':
					if (next >= argc) {
						inv.list = on ? invocation::listing::shopt : invocation::listing::reusable_shopt;
						break;
					}
					if (shopt::row(argv[next]) < 0)
						return fail("invalid shell option name", argv[next]);
					inv.bash_options.push_back({argv[next++], true, on});
					break;
				case 'D':
				case 'r': return fail("option not supported", word);
				default: {
					const std::string_view name = bash_option_name(*letter);
					if (name.empty())
						return fail("invalid option", word);
					inv.bash_options.push_back({name, false, on});
				}
			}
		}
		at = next;
	}
	return at;
}

// zsh's words for an option it does not have, and its status.
invocation& refuse_zsh_name(invocation& inv, const char* name) {
	inv.error = name == nullptr ? "string expected after -o" : "no such option";
	inv.error_operand = name;
	inv.error_status = 1;
	return inv;
}

} // namespace

emulation started_as(const char* argv0) noexcept {
	if (argv0 == nullptr)
		return emulation::lesh;
	std::string_view name{argv0};
	if (const size_t slash = name.rfind('/'); slash != std::string_view::npos)
		name.remove_prefix(slash + 1);
	if (name.starts_with('-'))
		name.remove_prefix(1);
	return zsh_opt::emulation_named(name);
}

bool apply_bash_options(shell_state& state, const invocation& inv) {
	for (const invocation::named_option& one : inv.bash_options) {
		option_change change;
		if (one.shopt) {
			change = change_shopt(state, static_cast<size_t>(shopt::row(one.name)), one.on);
		} else {
			change = set_bash_option(state, one.name, one.on);
			// lesh's own names, and zsh's: neither is one bash has.
			if (change == option_change::unknown)
				change = change_option_word(state, one.name, one.on);
		}
		if (change != option_change::applied) {
			report("%.*s: not supported", static_cast<int>(one.name.size()), one.name.data());
			return false;
		}
	}
	return true;
}

void list_for_invocation(const shell_state& state, invocation::listing what) {
	output_sink out{nullptr};
	const bool reusable = what == invocation::listing::reusable_options ||
	                      what == invocation::listing::reusable_shopt;
	if (what == invocation::listing::shopt || what == invocation::listing::reusable_shopt)
		list_shopt(state, out, reusable);
	else
		list_bash_options(state, out, reusable);
}

invocation parse_invocation(int argc, char** argv) {
	invocation inv;

	// `-c` does NOT take the next word. POSIX writes the form as
	// `sh -c [options] command_string [command_name [argument...]]`: the option list
	// CONTINUES after -c, and the command string is the FIRST OPERAND. Measured,
	// dash and bash agree on every corner of that - `-c -e code` sets errexit and
	// runs `code`, and `-c - code` and `-c -- code` both run `code`, because POSIX
	// says a single hyphen "shall be treated as the first operand and then ignored"
	// (startup-p.tst:158 and :169).
	//
	// Reading the next word instead was one bug wearing two faces (issue #44). It
	// walked ON past the command string, so `-c code -- -x` read `--` as the option
	// terminator and then took `-x` for $0, losing a positional parameter that dash
	// and bash both keep; and it ran the hyphen in `-c - code`. Both stay gone here,
	// because the option list ends at the first operand by construction and the
	// command string IS that operand.

	// TWO SEEDS, ONE TABLE. `-i` and `+i` need a THIRD answer - "neither was given"
	// - because POSIX then decides interactiveness from isatty rather than from the
	// command line, and this parser must not pretend to know. A `toggle` binds a
	// bool and a bool holds two answers, so the same table is stepped over the same
	// words into two structs seeded oppositely: a field that comes back the SAME
	// either way was written, and one that comes back as it was seeded was not.
	//
	// This is not #150's bug wearing a new hat. That was two DIFFERENT rules reading
	// one command line and disagreeing; this is one rule applied twice, which cannot.
	// It costs a few dozen byte compares, once, at startup.
	//
	// The same two seeds say which OPTIONS were written (#329): the probe starts
	// with every option of the table the other way round, so a row that comes
	// back equal in both was named. main() applies those, and only those, over
	// the preset.
	invocation_scan scan;
	invocation_scan probe;
	probe.interactive = true;
	const auto& table = shell_state::option_table();
	for (const auto& row : table)
		probe.*row.field = !(scan.*row.field);

	// THE ARRAY IS NULL-TERMINATED, and the parser reads it through that terminator
	// rather than through `argc`. ISO C 5.1.2.2.1 and POSIX XBD 8 both require
	// argv[argc] to be a null pointer, so this is the same array every other option
	// scan in the tree walks; `argc` is still what the operand indices are reported
	// against.
	char** cur = argv;
	// zsh's `--emulate NAME` (#286): first or not at all.
	if (argc > 1 && std::string_view{argv[1]} == "--emulate") {
		if (argv[2] == nullptr) {
			inv.error = "--emulate: argument required";
			inv.error_status = 1;
			return inv;
		}
		inv.emulate = zsh_opt::emulation_named(argv[2]);
		cur += 2;
	}
	int i = static_cast<int>(cur + 1 - argv);
	const bool bash =
		(inv.emulate ? *inv.emulate : started_as(argc > 0 ? argv[0] : nullptr)) == emulation::bash;
	if (bash) {
		inv.login = argc > 0 && argv[0][0] == '-';
		i = parse_bash_options(i, argc, argv, inv, scan.command_string);
	}
	const emulation preset = inv.emulate ? *inv.emulate : started_as(argc > 0 ? argv[0] : nullptr);
	const bool zsh = preset == emulation::zsh || preset == emulation::lesh;
	const auto zsh_option = [&](std::string_view name, bool on) {
		if (name == "rcs")
			inv.no_rc = !on;
		inv.zsh_options.emplace_back(static_cast<uint16_t>(zsh_opt::row(name)), on);
	};
	if (zsh && argc > 0 && argv[0] != nullptr && argv[0][0] == '-')
		zsh_option("login", true);
	// Under every other preset, the table.
	for (; !bash;) {
		// Every shell reads `+c` as `-c`.
		if (cur[1] != nullptr && std::string_view{cur[1]} == "+c") {
			scan.command_string = probe.command_string = true;
			++cur;
			continue;
		}
		// zsh's `--NAME`, `--help` and `--login` among them.
		if (zsh && cur[1] != nullptr && std::strncmp(cur[1], "--", 2) == 0 && cur[1][2] != '\0' &&
		    std::string_view{cur[1]} != "--emulate") {
			const std::string_view name{cur[1] + 2};
			bool enable = true;
			if (name == "help") {
				inv.help = true;
				return inv;
			}
			const int row = option_row_named(name, enable);
			if (row < 0)
				return refuse_zsh_name(inv, name.data());
			zsh_option(zsh_opt::at(static_cast<size_t>(row)).name, enable);
			++cur;
			continue;
		}
		// A word with a letter only zsh has, `-lc` or `-df`.
		if (zsh && zsh_opt::has_zsh_letter(cur[1])) {
			const char* const word = cur[1];
			const bool on = word[0] == '-';
			size_t taken = 1;
			for (const char* c = word + 1; *c != '\0'; ++c) {
				bool enable = on;
				if (*c == 'o') {
					const char* const name = c[1] != '\0' ? c + 1 : cur[2];
					const int row = name == nullptr ? -1 : option_row_named(name, enable);
					if (row < 0)
						return refuse_zsh_name(inv, name);
					zsh_option(zsh_opt::at(static_cast<size_t>(row)).name, enable);
					taken = c[1] != '\0' ? 1 : 2;
					break;
				}
				if (const std::string_view name = zsh_opt::option_of_letter(*c, enable); !name.empty()) {
					zsh_option(name, enable);
				} else if (*c == 'c' && on) {
					scan.command_string = probe.command_string = true;
				} else if (*c == 'i') {
					scan.interactive = probe.interactive = on;
				} else if (*c == 's') {
					scan.read_stdin = probe.read_stdin = on;
				} else {
					bool known = false;
					for (const auto& row : table)
						if (row.letter == *c) {
							scan.*row.field = probe.*row.field = on;
							known = true;
						}
					if (!known) {
						inv.error = "invalid option";
						inv.error_operand = word;
						return inv;
					}
				}
			}
			cur += taken;
			continue;
		}
		const option_word step = next_option_word(kInvocation, cur, scan);
		(void)next_option_word(kInvocation, cur, probe);
		if (step.err && cur[1] != nullptr && std::string_view{cur[1]} == "--emulate") {
			inv.error = "--emulate: must precede other options";
			inv.error_status = 1;
			return inv;
		}
		if (step.err) {
			// `-o` is the only row that takes an argument, so a missing one is its.
			if (step.err.kind == args::error_kind::missing_argument) {
				inv.error = "-o requires an option name";
				return inv;
			}
			// The whole WORD, which is what this parser has always named - `-xZ` and
			// `--nosuch` read better than the letter alone on a command line nobody
			// has run yet.
			inv.error = "invalid option";
			inv.error_operand = cur[1];
			return inv;
		}
		if (scan.name.data() != nullptr) {
			// One option table, shared with the `set` builtin, so `sh -o monitor` and
			// `set -o monitor` cannot disagree about which names exist. The sigil is
			// read off the word the stored view points into - `+o` clears.
			const bool enable = cur[1][0] == '-';
			// #165: whether the command line NAMED this one, which main() needs to
			// know before it writes the interactive default over it. Recorded here
			// rather than inferred from the value, because "off" and "not named"
			// are two different answers on an interactive shell.
			if (scan.name == "leshnici")
				inv.leshnici = enable;
			if (scan.name == "vi" || scan.name == "emacs")
				inv.editing_mode_named = true;
			bool row_enable = enable;
			int row = -1;
			if (scan.name == "zsh") {
				// A preset, not an option (#329): `emulate zsh` or `emulate sh`.
				inv.zsh = enable;
			} else if (shell_state::apply_option_name(scan, scan.name, enable)) {
				(void)shell_state::apply_option_name(probe, scan.name, enable);
			} else if (row = option_row_named(scan.name, row_enable); row >= 0) {
				// zsh's names (#319 item 8): `lesh -o shwordsplit +o nomatch`.
				zsh_option(zsh_opt::at(static_cast<size_t>(row)).name, row_enable);
			} else if (zsh) {
				return refuse_zsh_name(inv, scan.name.data());
			} else {
				inv.error = "invalid option name";
				inv.error_operand = scan.name.data();
				return inv;
			}
			scan.name = {};
			probe.name = {};
		}
		cur += step.consumed;
		if (step.done) {
			// A lone `-` or `+` ends the options too, and POSIX's obsolete `set -`
			// spelling means nothing on a command line, so it is consumed rather than
			// left to be read as the script's pathname. The parser stops at it - a
			// one-character word is an operand - and this is the utility saying what
			// its own first operand means, the way `trap` says a lone `-` is a reset.
			if (!step.separator && cur[1] != nullptr) {
				const std::string_view first{cur[1]};
				if (first == "-" || first == "+")
					cur += 1;
			}
			break;
		}
	}

	if (!bash) {
		inv.options = scan;
		for (size_t i = 0; i < table.size(); ++i)
			if (scan.*table[i].field == probe.*table[i].field)
				inv.options_named |= uint32_t{1} << i;
		inv.read_stdin = scan.read_stdin;
		inv.login = scan.login;
		// Written by either sigil, or by neither - see the two seeds above.
		if (scan.interactive == probe.interactive)
			inv.interactive = scan.interactive;
		i = static_cast<int>(cur + 1 - argv);
	}

	if (inv.error != nullptr)
		return inv;

	// Operand handling, and the part of POSIX's invocation grammar lesh had wrong:
	// with -c the first operand is the command string and the SECOND is $0
	// (command_name), NOT $1. Without -c the first operand is the script to run,
	// and a script's pathname is its own $0.
	if (scan.command_string) {
		if (i >= argc) {
			inv.error = "-c requires a command string";
			return inv;
		}
		inv.command_string = argv[i++];
		if (i < argc)
			inv.command_name = argv[i++];
	} else if (!inv.read_stdin && i < argc) {
		inv.script_path = argv[i];
		inv.command_name = argv[i];
		++i;
	}
	// With no operand to name it, $0 is argv[0] exactly as it was spelled - symlink
	// included - which is what dash, bash and zsh all report, and what
	// startup-p.tst's '$0 with -s' asserts. The fallback belongs HERE rather than in
	// main(): main() cannot be unit-tested, and leaving the answer to a literal
	// default in shell_state is how $0 came to be the string "lesh" for every
	// invocation that named no command_file (issue #43).
	//
	// This is $0, and #61 has since split what used to be one question about it.
	// A COMMAND-LINE diagnostic keeps the hardcoded `lesh: ` prefix, because dash
	// prints its own name there too rather than $0 - `dash: 0: -c requires an
	// argument`, whatever it was invoked as - and because there is no $0 yet when
	// the command line is what failed. A RUNTIME diagnostic now uses $0 and a
	// position, which is what dash and bash both do; see runtime/diagnostic.h.
	if (inv.command_name == nullptr && argc > 0)
		inv.command_name = argv[0];
	inv.first_argument = i;
	return inv;
}

void apply_interactive_defaults(shell_state& state,
                                const lesh::tl::vector<std::pair<uint16_t, bool>>& named) {
	for (const std::string_view name : kInteractiveDefaults) {
		const int row = zsh_opt::row(name);
		bool chosen = false;
		for (const auto& entry : named)
			chosen = chosen || static_cast<int>(entry.first) == row;
		if (!chosen)
			state.set_zsh_option(static_cast<size_t>(row), true);
	}
}

} // namespace lesh::runtime
