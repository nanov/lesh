// umask, ulimit, type, hash and fc (#274, #254).
//
// Before these, all five reached PATH. On macOS `/usr/bin/umask` and friends
// are wrappers that run the builtin of a CHILD `sh` and exit, so `umask 077;
// umask` printed 0022 and `ulimit -n 20` changed nothing, with status 0; on
// Linux they were command-not-found. Every one exists to read or change the
// shell it runs in, so every one is a builtin here, and every one is reported by
// name (see the registry rows in builtins.h).
//
// THE REFERENCE IS BASH where the shells disagree, because the flags the issue
// asks for (`type -t`/`-p`/`-P`, `hash -t`/`-d`/`-p`/`-l`, `umask -p`,
// `ulimit -H`/`-S`) are bash's and no other shell here has all of them. The
// places this file follows dash, zsh or POSIX instead are each said where they
// are decided, and the test file names the bash output it diverges from.

#include "runtime/bash_tables.h"
#include "runtime/builtins.h"

#include "runtime/command_hash.h"
#include "leshtl/inline_vector.h"
#include "runtime/diagnostic.h"
#include "substrate/args.h"
#include "substrate/numeric.h"
#include "substrate/stack_room.h"
#include "syntax/parser.h"

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include "leshtl/nul_terminated.h"
#include "leshtl/string.h"
#include <string_view>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include "leshtl/vector.h"

namespace lesh::runtime {

namespace {

constexpr int kUsage = 2;

void put(std::string_view text) { std::fwrite(text.data(), 1, text.size(), stdout); }

// A diagnostic among a listing's lines (`type a nosuch b`): standard output is
// flushed first, so a reader of both streams sees them in the order they were
// made, as bash's do.
__attribute__((format(printf, 1, 2)))
void report_after_output(const char* fmt, ...) {
	std::fflush(stdout);
	std::va_list args;
	va_start(args, fmt);
	vreport(fmt, args);
	va_end(args);
}

// ---------------------------------------------------------------------------
// umask
// ---------------------------------------------------------------------------

struct umask_opts {
	bool symbolic = false;   // -S
	bool reusable = false;   // -p
};

constexpr auto kUmask = args::spec<umask_opts>(
	args::option{'S', args::field<&umask_opts::symbolic>}.help("write the mask symbolically"),
	args::option{'p', args::field<&umask_opts::reusable>}
		.help("write the mask as a umask command"));

// The mask, read without changing it: `umask(2)` has no query form, so it is
// set and put straight back.
mode_t current_mask() noexcept {
	const mode_t mask = ::umask(0);
	(void)::umask(mask);
	return mask;
}

// `u=rwx,g=rx,o=rx`: the PERMISSIONS the mask leaves, which is what POSIX's
// `-S` writes and what every shell here prints.
tl::string symbolic_mask(mode_t mask) {
	const mode_t allowed = ~mask & 0777;
	tl::string out;
	const char who[] = {'u', 'g', 'o'};
	for (int i = 0; i < 3; ++i) {
		if (i != 0)
			out += ',';
		out += who[i];
		out += '=';
		const mode_t bits = (allowed >> (6 - 3 * i)) & 7;
		if (bits & 4)
			out += 'r';
		if (bits & 2)
			out += 'w';
		if (bits & 1)
			out += 'x';
	}
	return out;
}

// A symbolic mode, POSIX chmod's grammar, applied to the permissions the
// current mask allows: `[ugoa]*([-+=]([rwxXst]*|[ugo]))+` per comma-separated
// clause. An omitted `who` is `a` - for umask there is no mask to honour, which
// is the one difference from chmod. `X`, `s` and `t` are accepted and touch
// nothing a mask can hold, as in dash. False at the first byte that does not
// fit, with that byte in `bad`.
bool apply_symbolic(std::string_view text, mode_t& allowed, char& bad) {
	std::size_t i = 0;
	const mode_t before = allowed;
	for (;;) {
		mode_t who = 0;
		for (; i < text.size(); ++i) {
			const char c = text[i];
			if (c == 'u')
				who |= 0700;
			else if (c == 'g')
				who |= 0070;
			else if (c == 'o')
				who |= 0007;
			else if (c == 'a')
				who |= 0777;
			else
				break;
		}
		if (who == 0)
			who = 0777;
		if (i == text.size() || (text[i] != '+' && text[i] != '-' && text[i] != '=')) {
			bad = i == text.size() ? '\0' : text[i];
			return false;
		}
		while (i < text.size() && (text[i] == '+' || text[i] == '-' || text[i] == '=')) {
			const char op = text[i++];
			mode_t perm = 0;
			// A permcopy: one of `ugo`, standing for what that class had before
			// this umask, as in dash and bash.
			if (i < text.size() && (text[i] == 'u' || text[i] == 'g' || text[i] == 'o')) {
				const int shift = text[i] == 'u' ? 6 : text[i] == 'g' ? 3 : 0;
				const mode_t bits = (before >> shift) & 7;
				perm = bits << 6 | bits << 3 | bits;
				++i;
			} else {
				for (; i < text.size(); ++i) {
					const char c = text[i];
					if (c == 'r')
						perm |= 0444;
					else if (c == 'w')
						perm |= 0222;
					else if (c == 'x' || c == 'X')
						perm |= 0111;
					else if (c == 's' || c == 't')
						continue;
					else if (c == ',' || c == '+' || c == '-' || c == '=')
						break;
					else {
						bad = c;
						return false;
					}
				}
			}
			perm &= who;
			if (op == '+')
				allowed |= perm;
			else if (op == '-')
				allowed &= ~perm;
			else
				allowed = (allowed & ~who) | perm;
		}
		if (i == text.size())
			return true;
		if (text[i] != ',') {
			bad = text[i];
			return false;
		}
		++i;
	}
}

} // namespace

namespace utility {

// `umask [-p] [-S] [mode]`.
//
// `umask -S 022` SETS AND IS SILENT, which is dash's and zsh's answer and
// POSIX's (`-S` describes the output of the no-operand form). bash prints the
// new mask symbolically as well.
builtin_result umask(shell_state& state, char** argv) {
	const auto parsed = args::parse(kUmask, argv, state.like_zsh());
	if (parsed.err)
		return {report_option_error("umask", parsed.err)};
	const char* operand = *parsed.rest;
	if (zsh_refuses_count(state, "umask", parsed.rest, 0, 1)) [[unlikely]]
		return kZshRefused;
	if (operand == nullptr) {
		const mode_t mask = current_mask();
		if (parsed.opts.reusable)
			put(parsed.opts.symbolic ? "umask -S " : "umask ");
		if (parsed.opts.symbolic) {
			put(symbolic_mask(mask));
			put("\n");
		} else {
			// zsh writes the first zero of a mask that has bits for the owner.
			const bool three = state.like_zsh() && (mask & 0700) == 0;
			std::printf(three ? "%03o\n" : state.like_zsh() ? "0%03o\n" : "%04o\n",
			            static_cast<unsigned>(mask));
		}
		return {0};
	}

	const std::string_view text{operand};
	if (!text.empty() && text[0] >= '0' && text[0] <= '9') {
		const digit_run run = scan_digits(
			text, 8, numeric_limit(policy_for(numeric_site::umask_octal), false));
		if (run.consumed != text.size() || (run.overflowed && state.current_emulation().shell == emulation::bash)) {
			if (state.current_emulation().shell == emulation::sh) {
				report("umask: Illegal number: %s", operand);
				return {2};
			}
			// bash's wording and status.
			report("umask: %s: octal number out of range", operand);
			return {1, control_flow::normal, 1, failure_kind::operational};
		}
		state.note_umask_change();
		mode_t mask = 0;
		for (const char digit : text)  // the low bits of a number too large
			mask = (mask << 3 | static_cast<mode_t>(digit - '0')) & 07777;
		(void)::umask(mask);
		return {0};
	}

	mode_t allowed = ~current_mask() & 0777;
	char bad = '\0';
	if (!apply_symbolic(text, allowed, bad)) {
		if (bad == '\0')
			report("umask: %s: invalid symbolic mode", operand);
		else
			report("umask: `%c': invalid symbolic mode character", bad);
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	state.note_umask_change();
	(void)::umask(~allowed & 0777);
	return {0};
}

} // namespace utility

// ---------------------------------------------------------------------------
// ulimit
// ---------------------------------------------------------------------------

namespace {

// One resource as bash names it. `resource` -1 is `-p`, the pipe size, which is
// a constant of the system rather than a limit and can be read but never set.
struct limit_row {
	char letter;
	int resource;
	const char* description;
	const char* units;   // null for a bare count
	rlim_t factor;
};

constexpr int kPipeSize = -1;

// bash's table, in bash's order (by letter), each row compiled in only where
// the platform has the resource - which is why `ulimit -a` lists eleven rows on
// macOS and sixteen on Linux, exactly as bash does on each.
//
// `-c` AND `-f` ARE IN 512-BYTE BLOCKS, POSIX's unit and dash's and zsh's.
// bash uses 1024 outside its posix mode while still calling them "blocks"; a
// script that sets `ulimit -f` under one shell and reads it back under another
// should get the number it wrote.
constexpr limit_row kLimits[] = {
	{'c', RLIMIT_CORE, "core file size", "blocks", 512},
	{'d', RLIMIT_DATA, "data seg size", "kbytes", 1024},
#ifdef RLIMIT_NICE
	{'e', RLIMIT_NICE, "scheduling priority", nullptr, 1},
#endif
	{'f', RLIMIT_FSIZE, "file size", "blocks", 512},
#ifdef RLIMIT_SIGPENDING
	{'i', RLIMIT_SIGPENDING, "pending signals", nullptr, 1},
#endif
#ifdef RLIMIT_MEMLOCK
	{'l', RLIMIT_MEMLOCK, "max locked memory", "kbytes", 1024},
#endif
#ifdef RLIMIT_RSS
	{'m', RLIMIT_RSS, "max memory size", "kbytes", 1024},
#endif
	{'n', RLIMIT_NOFILE, "open files", nullptr, 1},
	{'p', kPipeSize, "pipe size", "512 bytes", 512},
#ifdef RLIMIT_MSGQUEUE
	{'q', RLIMIT_MSGQUEUE, "POSIX message queues", "bytes", 1},
#endif
#ifdef RLIMIT_RTPRIO
	{'r', RLIMIT_RTPRIO, "real-time priority", nullptr, 1},
#endif
	{'s', RLIMIT_STACK, "stack size", "kbytes", 1024},
	{'t', RLIMIT_CPU, "cpu time", "seconds", 1},
#ifdef RLIMIT_NPROC
	{'u', RLIMIT_NPROC, "max user processes", nullptr, 1},
#endif
	{'v', RLIMIT_AS, "virtual memory", "kbytes", 1024},
#ifdef RLIMIT_LOCKS
	{'x', RLIMIT_LOCKS, "file locks", nullptr, 1},
#endif
};

const limit_row* limit_named(char letter) noexcept {
	for (const limit_row& row : kLimits)
		if (row.letter == letter)
			return &row;
	return nullptr;
}

bool read_limit(const limit_row& row, bool hard, rlim_t& out) noexcept {
	if (row.resource == kPipeSize) {
		out = PIPE_BUF;
		return true;
	}
	struct ::rlimit now{};
	if (::getrlimit(row.resource, &now) != 0)
		return false;
	out = hard ? now.rlim_max : now.rlim_cur;
	return true;
}

void print_limit(const limit_row& row, bool hard, bool labelled) {
	if (labelled) {
		// bash's `printone`: the description left in twenty columns, the unit
		// and the letter right in twenty.
		char unit[40];
		if (row.units != nullptr)
			std::snprintf(unit, sizeof(unit), "(%s, -%c) ", row.units, row.letter);
		else
			std::snprintf(unit, sizeof(unit), "(-%c) ", row.letter);
		std::printf("%-20s %20s", row.description, unit);
	}
	rlim_t value = 0;
	if (!read_limit(row, hard, value)) {
		std::printf("\n");
		return;
	}
	if (value == RLIM_INFINITY)
		std::printf("unlimited\n");
	else
		std::printf("%llu\n", static_cast<unsigned long long>(value / row.factor));
}

} // namespace

namespace utility {

// `ulimit [-SHa] [-RESOURCE...] [limit]`.
//
// THE OPTION WORDS ARE READ BY HAND, not through `lesh::args`, because the
// ORDER of the resource letters is the output's order - `ulimit -n -c` writes
// the open-files line first, as bash does - and a table of booleans forgets it.
//
// SETTING WITH NEITHER -H NOR -S SETS BOTH, bash's and zsh's rule (dash sets
// both too); reading with neither reads the soft limit.
builtin_result ulimit(shell_state& state, char** argv) {
	bool hard = false;
	bool soft = false;
	bool all = false;
	tl::vector<const limit_row*> chosen;
	std::size_t i = 1;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word == "--") {
			++i;
			break;
		}
		if (word.size() < 2 || word[0] != '-')
			break;
		for (const char c : word.substr(1)) {
			if (c == 'H') {
				hard = true;
			} else if (c == 'S') {
				soft = true;
			} else if (c == 'a') {
				all = true;
			} else if (const limit_row* row = limit_named(c); row != nullptr) {
				chosen.push_back(row);
			} else {
				return {report_option_error("ulimit",
				                            args::error{args::error_kind::unknown_option, c})};
			}
		}
	}
	const char* operand = argv[i];
	if (operand != nullptr && argv[i + 1] != nullptr) {
		report("ulimit: too many arguments");
		return {kUsage};
	}

	if (all) {
		if (operand != nullptr) {
			report("ulimit: too many arguments");
			return {kUsage};
		}
		for (const limit_row& row : kLimits)
			print_limit(row, hard && !soft, true);
		return {0};
	}
	if (chosen.empty())
		chosen.push_back(limit_named('f'));

	if (operand == nullptr) {
		const bool labelled = chosen.size() > 1;
		for (const limit_row* row : chosen)
			print_limit(*row, hard && !soft, labelled);
		return {0};
	}

	const std::string_view text{operand};
	int status = 0;
	for (const limit_row* row : chosen) {
		struct ::rlimit now{};
		if (row->resource == kPipeSize || ::getrlimit(row->resource, &now) != 0) {
			report("ulimit: %s: cannot modify limit: %s", row->description,
			       std::strerror(EINVAL));
			status = 1;
			continue;
		}
		rlim_t value = 0;
		if (text == "unlimited") {
			value = RLIM_INFINITY;
		} else if (text == "hard") {
			value = now.rlim_max;
		} else if (text == "soft") {
			value = now.rlim_cur;
		} else {
			const numeric_result n = parse_integer(text, numeric_site::ulimit_value);
			if (n.status != numeric_parse::ok ||
			    static_cast<rlim_t>(n.value) > RLIM_INFINITY / row->factor) {
				report("ulimit: %s: invalid number", operand);
				return {1, control_flow::normal, 1, failure_kind::operational};
			}
			value = static_cast<rlim_t>(n.value) * row->factor;
		}
		const bool set_hard = hard || !soft;
		const bool set_soft = soft || !hard;
		if (set_hard)
			now.rlim_max = value;
		if (set_soft)
			now.rlim_cur = value;
		if (state.note_unscoped(shell_state::unscoped::rlimit))
			return {0};
		if (::setrlimit(row->resource, &now) != 0) {
			report("ulimit: %s: cannot modify limit: %s", row->description,
			       std::strerror(errno));
			status = 1;
		} else if (row->resource == RLIMIT_STACK) {
			stack_room::limit_changed();
		}
	}
	return {status, control_flow::normal, 1, failure_kind::operational};
}

} // namespace utility

// ---------------------------------------------------------------------------
// type
// ---------------------------------------------------------------------------

namespace {

struct type_opts {
	bool all = false;        // -a
	bool no_functions = false;  // -f
	bool path = false;       // -p
	bool force_path = false; // -P
	bool kind = false;       // -t
};

constexpr auto kType = args::spec<type_opts>(
	args::option{'a', args::field<&type_opts::all>}.help("write every place NAME is found"),
	args::option{'f', args::field<&type_opts::no_functions>}.help("do not look up functions"),
	args::option{'p', args::field<&type_opts::path>}
		.help("write the file that would run, if NAME is a file"),
	args::option{'P', args::field<&type_opts::force_path>}
		.help("search $PATH for NAME even when it is something else"),
	args::option{'t', args::field<&type_opts::kind>}
		.help("write one word: alias, keyword, function, builtin or file"));

// One answer `type` gives, in each of its three output forms.
void say(const type_opts& o, std::string_view name, const char* word, const char* line) {
	if (o.path || o.force_path)
		return;
	if (o.kind) {
		std::printf("%s\n", word);
		return;
	}
	std::printf("%.*s %s\n", static_cast<int>(name.size()), name.data(), line);
}

void say_file(const type_opts& o, std::string_view name, const char* path, bool hashed) {
	if (o.path || o.force_path)
		std::printf("%s\n", path);
	else if (o.kind)
		std::printf("file\n");
	else if (hashed)
		std::printf("%.*s is hashed (%s)\n", static_cast<int>(name.size()), name.data(),
		            path);
	else
		std::printf("%.*s is %s\n", static_cast<int>(name.size()), name.data(), path);
}

// Writes what each name is, and answers how many are nothing. See `type`.
size_t describe(shell_state& state, const type_opts& o, const char* who, char* const* names) {
	// bash finds no alias where it expands none: in a script.
	const bool bash = state.current_emulation().shell == emulation::bash;
	const bool aliases = !bash || state.opts().on(zsh_opt::opt::aliases);
	size_t missing = 0;
	for (char* const* at = names; *at != nullptr; ++at) {
		const std::string_view name{*at};
		bool found = false;
		if (!o.force_path) {
			if (std::string_view value; aliases && state.find_alias(name, value)) {
				found = true;
				if (!o.path && !o.kind)
					std::printf("%.*s is aliased to `%.*s'\n", static_cast<int>(name.size()),
					            name.data(), static_cast<int>(value.size()), value.data());
				else
					say(o, name, "alias", "");
			}
			if ((!found || o.all) && syntax::is_reserved_word(name)) {
				found = true;
				say(o, name, "keyword", "is a shell keyword");
			}
			if ((!found || o.all) && !o.no_functions && state.has_function(name)) {
				found = true;
				say(o, name, "function", "is a function");
				if (!o.path && !o.kind && bash) {
					tl::string text;
					write_function_text(text, state, name);
					std::fwrite(text.data(), 1, text.size(), stdout);
				}
			}
			if ((!found || o.all) && classify_builtin(state, name) != builtin_kind::none) {
				found = true;
				const bool special = state.current_emulation().shell == emulation::sh &&
				                     classify_builtin(state, name) == builtin_kind::special;
				say(o, name, "builtin",
				    special ? "is a special shell builtin" : "is a shell builtin");
			}
		}
		if (!found || o.all) {
			if (name.find('/') != std::string_view::npos) {
				const tl::nul_terminated given{name};
				if (is_executable_file(given.c_str())) {
					found = true;
					say_file(o, name, given.c_str(), false);
				}
			} else if (const std::string_view path = state.search_path(); o.all) {
				for_each_on_path(name, path, [&](const char* match) {
					found = true;
					say_file(o, name, match, false);
					return true;
				});
			} else if (const char* hashed = state.commands().find(name, path)) {
				found = true;
				say_file(o, name, hashed, true);
			} else {
				for_each_on_path(name, path, [&](const char* match) {
					found = true;
					say_file(o, name, match, false);
					return false;
				});
			}
		}
		if (!found) {
			if (!o.kind && !o.path && !o.force_path)
				report_after_output("%s: %.*s: not found", who, static_cast<int>(name.size()),
				                    name.data());
			++missing;
		}
	}
	return missing;
}

} // namespace

namespace utility {

// `type [-afptP] name...`, bash's.
//
// THE ORDER is the command search's: alias, keyword, function, builtin, file -
// the order `command -V` (executor.cpp) reports in too. Without `-a` the first
// answer is the only one.
//
// THE WORDING IS BASH'S, and it differs from `command -V`'s (dash's) on
// purpose: `type` is bash's utility and its `-t`/`-p` forms are bash's, so a
// script parsing `type foo` output expects `is aliased to` and `is a shell
// builtin` for `export` too. Two places are not bash's:
//
//   - A FUNCTION IS `f is a function` and, in the bash preset, its text after
//     it as in bash, in the one format every preset prints a function in.
//   - Nothing is written for `-t` or `-p` on a name that is not found, as bash;
//     the plain form reports it on standard error, as bash, and the status is 1
//     for that name - bash's, where dash answers 127.
//
// KEEPING STATS TO A MINIMUM: a name that is an alias, keyword, function or
// builtin touches no file at all unless `-a` or `-P` asks for files too; a
// hashed name is answered from the table; only an unhashed file searches, and
// it stops at the first match unless `-a`.
//
// UNDER ZSH `type` IS `whence -v`, wording and all, and a name that is not
// found is an answer on standard output. bash's -t and -P, which zsh has not,
// keep bash's form there.
builtin_result type(shell_state& state, char** argv) {
	if (state.like_zsh()) {
		bool bash_form = false;
		for (char** at = argv + 1; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '-'; ++at)
			for (const char* letter = *at; *letter != '\0'; ++letter)
				bash_form |= *letter == 't' || *letter == 'P';
		if (!bash_form)
			return builtin_whence(state, argv);
	}
	const auto parsed = args::parse(kType, argv);
	if (parsed.err)
		return {report_option_error("type", parsed.err)};
	const int missing = state.current_emulation().shell == emulation::sh ? 127 : 1;  // dash's
	return {describe(state, parsed.opts, "type", parsed.rest) == 0 ? 0 : missing, control_flow::normal, 1,
	        failure_kind::operational};
}

int describe_names(shell_state& state, const char* who, char* const* names) {
	size_t count = 0;
	while (names[count] != nullptr)
		++count;
	return describe(state, {}, who, names) == count ? 1 : 0;
}

} // namespace utility

// ---------------------------------------------------------------------------
// hash
// ---------------------------------------------------------------------------

namespace {

struct hash_opts {
	bool forget = false;      // -d
	bool reusable = false;    // -l
	bool reset = false;       // -r
	bool show = false;        // -t
	std::string_view path{};  // -p PATH
};

constexpr auto kHash = args::spec<hash_opts>(
	args::option{'d', args::field<&hash_opts::forget>}.help("forget each NAME"),
	args::option{'l', args::field<&hash_opts::reusable>}
		.help("write the table as hash commands"),
	args::option{'p', args::field<&hash_opts::path>, args::value("PATHNAME")}
		.help("remember PATHNAME as each NAME, searching nothing"),
	args::option{'r', args::field<&hash_opts::reset>}.help("forget every remembered location"),
	args::option{'t', args::field<&hash_opts::show>}
		.help("write the remembered location of each NAME"));

void print_reusable(std::string_view name, const char* path) {
	// bash writes `builtin hash -p`; lesh has no `builtin` builtin, and the
	// point of `-l` is a line this shell reads back.
	std::printf("hash -p %s %.*s\n", path, static_cast<int>(name.size()), name.data());
}

builtin_result operational(int status) {
	return {status, control_flow::normal, 1, failure_kind::operational};
}

} // namespace

namespace utility {

// `hash [-lr] [-p pathname] [-dt] [name...]`, bash's, over the table the
// command search fills (runtime/command_hash.h). The lesh and zsh presets have
// zsh's, and of bash's what `-l`, `-p` and `-t` ask for.
//
// THE SAME INTERACTIVE OR NOT. #254 asked whether a non-interactive shell
// should answer differently; it does not have to, because the table is the
// runtime's and is filled by every external command any shell runs - the
// interactive host's directory cache (#249) is a different thing, flushed at
// every command boundary already, which is what `hash -r` would have asked of
// it.
//
// bash's listing order is its hash buckets'; this one is sorted by name. A
// builtin, a function or a name with a slash is not remembered and not an
// error, as bash. `hash -l` writes `hash -p ...`, not bash's `builtin hash
// -p ...`: lesh has no `builtin`.
builtin_result hash(shell_state& state, char** argv) {
	if (hash_is_zshs(state, argv))
		return zsh_hash_builtin(state, argv);
	auto parsed = args::parse(kHash, argv);
	if (parsed.err)
		return {report_option_error("hash", parsed.err)};
	const hash_opts& o = parsed.opts;
	const bool assign = o.path.data() != nullptr;
	char** names = parsed.rest;
	const std::string_view path = state.search_path();
	// A listing changes nothing, but `hash` with -r or a name does (#331).
	if (o.reset || *names != nullptr)
		state.note_command_hash_write();
	command_hash& table = state.commands();

	if (o.reset && *names != nullptr && zsh_refuses_count(state, "hash", names, 0, 0))
		return kZshRefused;
	if (o.reset)
		table.clear();

	if (*names == nullptr) {
		if (assign) {
			report("hash: -p: a NAME is required");
			return {kUsage};
		}
		if (o.forget || o.show) {
			report("hash: -%c: option requires an argument", o.forget ? 'd' : 't');
			return operational(1);
		}
		if (o.reset)
			return {0};
		// Sorted by name; the table's own order is the order names were
		// remembered.
		struct row {
			std::string_view name;
			const command_hash::entry* one;
		};
		tl::inline_vector<row, 32> rows;
		table.for_each(path, [&](std::string_view name, const command_hash::entry& one) {
			rows.push_back({name, &one});
		});
		std::sort(rows.begin(), rows.end(),
		          [](const row& a, const row& b) { return a.name < b.name; });
		const bool paths_alone = state.current_emulation().shell == emulation::sh && !o.reusable;
		if (rows.empty()) {
			if (!state.like_zsh() && !paths_alone)
				std::printf("hash: hash table empty\n");
			return {0};
		}
		if (!o.reusable && !paths_alone)
			std::printf("hits\tcommand\n");
		for (const auto& [name, one] : rows) {
			if (o.reusable)
				print_reusable(name, one->path.c_str());
			else if (paths_alone)
				std::printf("%s\n", one->path.c_str());
			else
				std::printf("%4u\t%s\n", static_cast<unsigned>(one->hits), one->path.c_str());
		}
		return {0};
	}

	int status = 0;
	const bool several = names[1] != nullptr;
	for (char** at = names; *at != nullptr; ++at) {
		const std::string_view name{*at};
		if (assign) {
			table.assign(name, o.path, path);
		} else if (o.forget) {
			if (!table.forget(name, path)) {
				report_after_output("hash: %s: not found", *at);
				status = 1;
			}
		} else if (o.show) {
			const char* const where = table.find(name, path);
			if (where == nullptr) {
				report_after_output("hash: %s: not found", *at);
				status = 1;
			} else if (o.reusable) {
				print_reusable(name, where);
			} else if (several) {
				std::printf("%s\t%s\n", *at, where);
			} else {
				std::printf("%s\n", where);
			}
		} else if (name.find('/') != std::string_view::npos || state.has_function(name) ||
		           classify_builtin(state, name) != builtin_kind::none) {
			// Nothing the table could hold, and bash calls it success.
		} else if (table.remember(name, path, false) == nullptr) {
			report_after_output("hash: %s: not found", *at);
			status = 1;
		}
	}
	return operational(status);
}

} // namespace utility

// ---------------------------------------------------------------------------
// fc
// ---------------------------------------------------------------------------

namespace {

// The history as `fc` numbers it. THE EVENTS ARE THE STORE'S WALK, reversed:
// event 1 is the oldest entry the walk reaches and event N the newest, which
// is the command before the `fc` line (the running line is pending and not
// walked). The walk is the one Up and the autosuggester read - deduplicated,
// this session's commands ranked above a sibling's - so `fc -s` re-runs
// exactly what one Up would recall, and the number `fc -l` prints for a line
// is stable while no command runs.
//
// TWO WALKS, NOT A COPY. Numbering needs N, and a store holds up to 256 Ki
// entries; counting is a walk that keeps nothing, and the second keeps only
// the range asked for.
class fc_history {
public:
	explicit fc_history(const history_console* console) : _console(console) {
		if (_console != nullptr)
			_console->for_each_event_newest_first([this](std::string_view) {
				++_count;
				return true;
			});
	}

	[[nodiscard]] std::size_t count() const noexcept { return _count; }

	// Event number of the newest entry starting with `prefix`, or 0.
	[[nodiscard]] std::size_t newest_starting_with(std::string_view prefix) const {
		std::size_t index = 0;
		std::size_t found = 0;
		if (_console != nullptr)
			_console->for_each_event_newest_first([&](std::string_view entry) {
				++index;
				if (entry.starts_with(prefix)) {
					found = _count + 1 - index;
					return false;
				}
				return true;
			});
		return found;
	}

	// Events `low`..`high` (1-based, inclusive), oldest first.
	void range(std::size_t low, std::size_t high, tl::vector<tl::string>& out) const {
		out.clear();
		if (_console == nullptr || low == 0 || low > high)
			return;
		out.resize(high - low + 1);
		std::size_t number = _count + 1;
		_console->for_each_event_newest_first([&](std::string_view entry) {
			--number;
			if (number < low)
				return false;
			if (number <= high)
				out[number - low].assign(entry);
			return true;
		});
	}

private:
	const history_console* _console;
	std::size_t _count = 0;
};

// What a `first` or `last` operand names. A number is an event (negative: back
// from the newest, `-1` being the previous command); anything else is the
// newest event starting with it. 0 when nothing matches; a number outside the
// history is CLAMPED into it, as bash clamps `fc -l 99`.
std::size_t resolve_event(const fc_history& history, std::string_view operand) {
	const std::size_t n = history.count();
	if (n == 0)
		return 0;
	const numeric_result parsed = parse_integer(operand, numeric_site::fc_event);
	if (parsed.status == numeric_parse::not_a_number)
		return history.newest_starting_with(operand);
	const auto count = static_cast<int64_t>(n);
	int64_t value = parsed.value;
	if (value < 0)
		value = value < -count ? 0 : count + 1 + value;
	if (value == 0 && parsed.value < 0)
		return 1;
	if (value == 0 || value > count)
		return n;
	return static_cast<std::size_t>(value);
}

// `fc -s [old=new] [command]`'s substitution: the FIRST occurrence, POSIX's
// rule and zsh's. bash replaces every occurrence.
tl::string substitute(std::string_view text, std::string_view old_new) {
	const std::size_t eq = old_new.find('=');
	const std::string_view from = old_new.substr(0, eq);
	const std::string_view to = old_new.substr(eq + 1);
	tl::string out;
	const std::size_t at = from.empty() ? std::string_view::npos : text.find(from);
	if (at == std::string_view::npos) {
		out.assign(text);
		return out;
	}
	out.reserve(text.size() - from.size() + to.size());
	out.append(text.substr(0, at));
	out.append(to);
	out.append(text.substr(at + from.size()));
	return out;
}

// Echoes what is about to run, on standard error as bash does, and runs it in
// place of the `fc` line in the history.
int rerun(shell_state& state, std::string_view command, source_runner run, void* self) {
	std::fwrite(command.data(), 1, command.size(), stderr);
	if (command.empty() || command.back() != '\n')
		std::fputc('\n', stderr);
	std::fflush(stderr);
	if (history_console* console = state.history())
		console->replace_current(command.ends_with('\n') ? command.substr(0, command.size() - 1)
		                                                  : command);
	return run(self, command);
}

// The editor `fc` runs: `-e`'s, then `$FCEDIT`, then `$EDITOR`, then `vi` -
// bash's chain (POSIX's default is `ed`, which nobody has).
std::string_view editor_of(const shell_state& state, std::string_view given) {
	if (!given.empty())
		return given;
	std::string_view value;
	if (state.lookup("FCEDIT", value) && !value.empty())
		return value;
	if (state.lookup("EDITOR", value) && !value.empty())
		return value;
	return "vi";
}

void append_single_quoted(tl::string& out, std::string_view text) {
	out += '\'';
	for (const char c : text) {
		if (c == '\'')
			out += "'\\''";
		else
			out += c;
	}
	out += '\'';
}

} // namespace

// The lines `fc` edits: `text` in a temporary file, the editor on it, and what
// it left in `result`. Not zero, a status, when the editor failed.
int edit_for_fc(shell_state& state, std::string_view editor, const tl::string& text,
                tl::string& result, source_runner run, void* self) {
	const char* tmpdir = std::getenv("TMPDIR");
	tl::string file{std::string_view{tmpdir != nullptr && *tmpdir != '\0' ? tmpdir : "/tmp"}};
	if (file.back() != '/')
		file += '/';
	file += "lesh-fc.XXXXXX";
	const int fd = ::mkstemp(file.data());
	if (fd < 0) {
		report("fc: cannot create a temporary file: %s", std::strerror(errno));
		return 1;
	}
	const bool written =
		::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
	::close(fd);
	if (!written) {
		report("fc: %s: %s", file.c_str(), std::strerror(errno));
		::unlink(file.c_str());
		return 1;
	}

	tl::string command{editor_of(state, editor)};
	command += ' ';
	append_single_quoted(command, file);
	const int edited = run(self, command);
	if (edited != 0) {
		// bash: an editor that failed runs nothing.
		::unlink(file.c_str());
		return edited;
	}
	if (std::FILE* in = std::fopen(file.c_str(), "r")) {
		char chunk[4096];
		std::size_t got = 0;
		while ((got = std::fread(chunk, 1, sizeof(chunk), in)) > 0)
			result.append(chunk, got);
		std::fclose(in);
	}
	::unlink(file.c_str());
	return 0;
}

// `fc [-e ename] [-lnr] [first [last]]` and `fc -s [old=new] [command]`.
//
// READ BY HAND, because `-2` is an OPERAND here - POSIX's `first` and `last`
// may be negative, and every shell reads `fc -l -2` as "from two back" - where
// `lesh::args` would take it for an option letter `2`.
//
// THE FORMAT IS BASH'S: `N\t COMMAND` (`\t COMMAND` under `-n`). zsh writes
// `%5d  COMMAND`. A non-interactive shell has no history and answers as bash
// does: `fc -l` lists nothing, `fc` edits nothing, both with status 0, and
// `fc -s` says "no command found" with status 1.
int run_fc(shell_state& state, char** argv, source_runner run, void* self) {
	if (state.current_emulation().shell == emulation::bash)
		return run_bash_fc(state, argv, run, self);
	if (state.current_emulation().shell != emulation::sh)
		return run_zsh_fc(state, argv, run, self);
	bool list = false;
	bool numbers = true;
	bool reverse = false;
	bool substitute_mode = false;
	std::string_view editor;
	std::size_t i = 1;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word == "--") {
			++i;
			break;
		}
		if (word.size() < 2 || word[0] != '-' || (word[1] >= '0' && word[1] <= '9'))
			break;
		for (std::size_t c = 1; c < word.size(); ++c) {
			switch (word[c]) {
			case 'l':
				list = true;
				break;
			case 'n':
				numbers = false;
				break;
			case 'r':
				reverse = true;
				break;
			case 's':
				substitute_mode = true;
				break;
			case 'e':
				if (c + 1 < word.size()) {
					editor = word.substr(c + 1);
				} else if (argv[i + 1] != nullptr) {
					editor = argv[++i];
				} else {
					return report_option_error(
						"fc", args::error{args::error_kind::missing_argument, 'e'});
				}
				c = word.size();
				break;
			default:
				return report_option_error(
					"fc", args::error{args::error_kind::unknown_option, word[c]});
			}
		}
	}
	char** operands = argv + i;
	// POSIX: `-e -` is `-s`.
	if (editor == "-")
		substitute_mode = true;

	const fc_history history{state.history()};

	if (substitute_mode) {
		std::string_view old_new;
		if (*operands != nullptr && std::strchr(*operands, '=') != nullptr)
			old_new = *operands++;
		const std::size_t event =
			*operands == nullptr ? history.count() : resolve_event(history, *operands);
		if (event == 0) {
			report("fc: no command found");
			return 1;
		}
		tl::vector<tl::string> found;
		history.range(event, event, found);
		const tl::string command =
			old_new.empty() ? std::move(found.front()) : substitute(found.front(), old_new);
		return rerun(state, command, run, self);
	}

	if (operands[0] != nullptr && operands[1] != nullptr && operands[2] != nullptr) {
		report("fc: too many arguments");
		return kUsage;
	}
	if (history.count() == 0)
		return 0;

	// The range. Listing defaults to the last sixteen; editing to the previous
	// command alone. A `first` alone lists through the newest and edits just
	// itself.
	std::size_t first = 0;
	std::size_t last = 0;
	if (operands[0] == nullptr) {
		last = history.count();
		first = list ? (last > 16 ? last - 15 : 1) : last;
	} else {
		first = resolve_event(history, operands[0]);
		last = operands[1] != nullptr ? resolve_event(history, operands[1])
		                              : (list ? history.count() : first);
	}
	if (first == 0 || last == 0) {
		report("fc: history specification out of range");
		return 1;
	}
	// POSIX: a `first` after `last` is the same range, written backwards.
	if (first > last) {
		std::swap(first, last);
		reverse = !reverse;
	}
	tl::vector<tl::string> events;
	history.range(first, last, events);

	if (list) {
		for (std::size_t k = 0; k < events.size(); ++k) {
			const std::size_t at = reverse ? events.size() - 1 - k : k;
			if (numbers)
				std::printf("%zu", first + at);
			std::printf("\t %s\n", events[at].c_str());
		}
		return 0;
	}

	tl::string text;
	for (std::size_t k = 0; k < events.size(); ++k) {
		text += events[reverse ? events.size() - 1 - k : k];
		text += '\n';
	}
	tl::string result;
	if (const int edited = edit_for_fc(state, editor, text, result, run, self); edited != 0)
		return edited;
	if (result.view().find_first_not_of(" \t\n") == std::string_view::npos)
		return 0;
	return rerun(state, result, run, self);
}

} // namespace lesh::runtime
