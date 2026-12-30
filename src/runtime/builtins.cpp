#include "runtime/builtins.h"
#include "runtime/alias_packs.h"
#include "substrate/unwind_canary.h"

#include "runtime/arithmetic.h"

#include "runtime/cooperation.h"
#include "runtime/diagnostic.h"
#include "runtime/nul_values.h"
#include "substrate/collate.h"
#include "runtime/option_word.h"
#include "runtime/escape.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/zle.h"
#include "substrate/args.h"
#include "substrate/grapheme.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"
#include "substrate/stack_room.h"
#include "leshtl/clock.h"
#include "leshtl/decimal.h"
#include "leshtl/nul_terminated.h"

#include <cctype>
#include <charconv>
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <cstdint>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <utility>
#include <algorithm>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
// `__fpurge` lives here on glibc and musl; the BSDs and macOS spell it `fpurge`
// in <stdio.h> and have no <stdio_ext.h>.
#if __has_include(<stdio_ext.h>)
#include <stdio_ext.h>
#define LESH_HAS_STDIO_EXT 1
#else
#define LESH_HAS_STDIO_EXT 0
#endif

namespace lesh::runtime {

bool stat_device_operand(const char* path, struct stat& into) noexcept {
	if (std::strncmp(path, "/dev/fd/", 8) == 0) {
		const char* const digits = path + 8;
		const std::string_view text{digits};
		int fd = -1;
		const auto [end, error] = std::from_chars(digits, digits + text.size(), fd);
		if (error == std::errc{} && *end == '\0' && fd >= 0)
			return ::fstat(fd, &into) == 0;
	}
	return ::stat(path, &into) == 0;
}

namespace {

size_t argc_of(char** argv) noexcept {
	size_t n = 0;
	while (argv[n] != nullptr)
		++n;
	return n;
}

// Defined further down, beside `trap`'s re-inputtable listing. `export` and
// `readonly` need it, and they come first in the file.
void put_single_quoted(output_sink& out, std::string_view text);

// --- regular builtins --------------------------------------------------------

builtin_result builtin_true(shell_state&, char**) { return {0}; }
builtin_result builtin_false(shell_state&, char**) { return {1}; }

// dash's `conv_escape_str`: `\0` takes up to three more octal digits, `\1` to
// `\7` two, and an unknown escape - `\e`, `\E`, `\x` and `\u` among them -
// stands as written. False when it met `\c`, which ends all output, the newline
// too.
bool put_dash_escaped(output_sink& out, const char* text) {
	for (;;) {
		const size_t run = std::strcspn(text, "\\");
		out.put(std::string_view{text, run});
		text += run;
		if (*text == '\0')
			return true;
		++text;
		if (*text == 'c')
			return false;
		int value = '\\';
		if (*text != 'e' && *text != 'E') {
			if (*text == '0' && escape::is_octal(text[1]))
				++text;
			text = escape::read(text, value);
		}
		out.put(static_cast<char>(value));
	}
}

builtin_result builtin_echo(shell_state& state, char** argv) {
	// bsdecho OFF - the lesh and zsh presets - is zsh's echo (#341): -n, -e
	// and -E, and `echo 'a\nb'` prints two lines. See zsh_echo.
	//
	// bsdecho ON in the sh preset is this one, dash's (the owner's decision,
	// #468): one leading `-n` is the only option, so `-e`, `-E` and `-` are
	// operands, and the backslash escapes XSI specifies are always read.
	//
	// `echo` GETS NO SPEC (#148), and the reasoning was re-read against the corpus
	// rather than carried over. POSIX gives `echo` no OPTIONS section at all, so a
	// word in option position that is not `-n` is an ARGUMENT and has to be
	// printed. A table cannot say that: a spec with an `n` row refuses `-Z`, and a
	// spec with no rows refuses it too. Measured at 634e4c8:
	//
	//     lesh   echo -Z    -Z      dash   echo -Z    -Z
	//     bash   echo -Z    -Z      zsh    echo -Z    -Z
	//
	// zsh spells the same exemption as a flag on its table row (BINF_SKIPINVALID:
	// "a word containing any unknown char is an operand"), which this parser does
	// not have and should not grow for one utility. Six lines of special case are
	// less code than the row that would replace them, and `--` stays absent here
	// for the same reason - `echo --` prints `--`, as it does in dash.
	if (!state.opts().on(zsh_opt::opt::bsdecho))
		return zsh_echo(state, argv);
	// `setopt bsdecho` outside the sh preset is zsh's: its echo,
	// with escapes only after -e.
	// bash's is the same: `-n`, `-e` and `-E`.
	if (state.current_emulation().shell != emulation::sh) [[unlikely]]
		return zsh_echo(state, argv, true);
	size_t first = 1;
	bool newline = true;
	if (argv[1] != nullptr && std::strcmp(argv[1], "-n") == 0) {
		newline = false;
		first = 2;
	}
	output_sink out{state.captured_output()};
	for (size_t i = first; argv[i] != nullptr; ++i) {
		if (i > first)
			out.put(' ');
		if (!put_dash_escaped(out, argv[i]))
			return {0};
	}
	if (newline)
		out.put('\n');
	return {0};
}

// `cd`'s two modes, POSIX XCU `cd` - and `pwd`'s, which are the same two. -L is the
// DEFAULT: `..` is resolved against the LOGICAL working directory, so a symlink
// followed on the way in is unfollowed on the way out. -P hands the path to chdir
// and reads the answer back, so PWD holds a physical path. #24 chose the logical PWD
// deliberately and this does not disturb it - -P is a second mode BESIDE it, not a
// rework of it.
//
// Which directory each mode NAMES is decided in shell_state, not here: `cd` and
// `pwd` are two views of one working directory and a shell whose two builtins
// disagree about where it is would be worse than one that is wrong in both (#51).
// `unspecified` is neither letter given: logical, or physical under zsh's
// chaselinks.
enum class cd_mode {
	unspecified,
	logical,
	physical,
};

[[nodiscard]] cd_mode resolved(cd_mode mode, const shell_state& state) noexcept {
	if (mode != cd_mode::unspecified)
		return mode;
	return state.opts().on(zsh_opt::opt::chaselinks) ? cd_mode::physical : cd_mode::logical;
}

// The options the two share, as two rows of a table rather than a scan (#148).
// POSIX gives both utilities the same pair and the same tie-break: the LAST of
// -L and -P wins, inside an option group as well as across them, so `-P -L -PL`
// is -L for either. Binding both letters to ONE field is what makes that true -
// the second write simply overwrites the first, with no group bookkeeping to get
// wrong inside a cluster, which is what cd-p.tst:354 and :365 assert.
//
// -e IS CD'S ALONE, so `pwd` declares two rows where `cd` declares three and
// `pwd -e` is an illegal option - which is dash's behaviour and this tree's.
// POSIX -e: with -P, say so when the new working directory cannot be determined.
// It has no meaning under -L, where PWD is COMPUTED rather than read back and
// therefore always known, and POSIX leaves that combination unspecified - so it
// is accepted and has no effect. dash rejects -e outright, which is what fails it
// cd-p.tst's 'exit status of success with -e'; the divergence is deliberate and
// recorded in #46.
//
// A lone `-` is cd's OLDPWD OPERAND rather than an empty option group, and the
// parser knows it: XBD 12.2 says a word of one character is an operand.
struct directory_opts {
	cd_mode mode = cd_mode::unspecified;   // POSIX: the default is -L
	bool require_pwd = false;          // -e
	bool quiet = false;                // cd -q: no chpwd (#368)
	bool no_links = false;             // cd -s: not through a symlink
};

constexpr auto kCd = args::spec<directory_opts>(
	args::option{'L', args::field<&directory_opts::mode>, cd_mode::logical}
		.help("resolve .. against the logical working directory"),
	args::option{'P', args::field<&directory_opts::mode>, cd_mode::physical}
		.help("resolve .. against the physical working directory"),
	args::option{'e', args::field<&directory_opts::require_pwd>}
		.help("with -P, fail when the new working directory cannot be determined"),
	args::option{'q', args::field<&directory_opts::quiet>}
		.help("do not run the chpwd hook"),
	args::option{'s', args::field<&directory_opts::no_links>}
		.help("refuse a path that goes through a symbolic link"));

constexpr auto kPwd = args::spec<directory_opts>(
	args::option{'L', args::field<&directory_opts::mode>, cd_mode::logical}
		.help("report the logical working directory"),
	args::option{'P', args::field<&directory_opts::mode>, cd_mode::physical}
		.help("report the physical working directory"));

namespace {
// `pwd -P`. zsh still says the name it went to when the directory is gone. bash
// forgets that name here when nothing has it any more: a renamed directory.
tl::string physical_for_pwd(shell_state& state) {
	tl::string here = shell_state::physical_working_directory();
	if (here.empty()) {
		if (state.like_zsh())
			here.assign(state.working_directory());
	} else if (state.current_emulation().shell == emulation::bash &&
	           ::access(tl::nul_terminated{state.working_directory()}.c_str(), F_OK) != 0) {
		state.set_working_directory(here.view());
	}
	return here;
}
} // namespace

// POSIX `pwd`. -L reports the LOGICAL working directory, the name `cd` moved to,
// and -P reports the physical one.
//
// Both halves were missing. The options were not read at all, so `pwd -P` printed
// the logical answer; and it printed $PWD, so after `readonly PWD; cd sub` - a cd
// that moved the shell and could not record it - `pwd` kept printing the directory
// the shell had left (#51).
builtin_result builtin_pwd(shell_state& state, char** argv) {
	const auto parsed = args::parse(kPwd, argv, state.like_zsh());
	if (parsed.err)
		return {report_option_error("pwd", parsed.err)};
	if (zsh_refuses_count(state, "pwd", parsed.rest, 0, 0)) [[unlikely]]
		return kZshRefused;
	const cd_mode mode = resolved(parsed.opts.mode, state);
	// Operands are IGNORED rather than diagnosed, which is where `pwd` parts from
	// `cd`: #46 diagnoses `cd a b` because taking the first operand and dropping the
	// rest lands the shell somewhere the user did not name. An extra operand to `pwd`
	// changes no answer, so refusing it would be a divergence from dash that buys
	// nothing.

	const tl::string here = mode == cd_mode::logical
		? state.logical_working_directory()
		: physical_for_pwd(state);
	if (here.empty()) {
		// getcwd could not answer: the directory has been removed under the shell.
		// dash reports and fails here too, and printing nothing at status zero would
		// be a wrong answer a script would act on.
		report("pwd: %s", std::strerror(errno));
		return {1};
	}
	output_sink out{state.captured_output()};
	out.put(here);
	out.put('\n');
	return {0};
}

// POSIX `cd` step 10's canonicalization: a `.` component is deleted and a `..`
// deletes the component before it, LEXICALLY - the filesystem is not consulted for
// the resolution itself.
//
// That is what makes the working directory logical: symlinks are not resolved
// unless -P is given, so `cd /tmp` on a system where /tmp links to /private/tmp
// must still report /tmp. Using the real path here is a difference dash catches
// immediately, and it matters because `cd ..` after following a symlink should
// return where the user came from rather than where the link pointed.
//
// The ONE filesystem access is step 10(b)(i): the component preceding a `..` must
// name a directory, or `cd` fails. Without it `cd ./file/../dev` succeeds by
// cancelling `file/..` out of a path no resolution could ever walk - which is what
// dash does, and what cd-p.tst's 'non-directory file in operand component (-L)'
// and 'non-existing file in operand component (-L)' fail dash for. `offender` is
// the prefix that failed so the diagnostic can name it, with errno as the stat
// left it.
//
// `trusted` is the length of the PWD the operand was joined onto, or 0. A prefix
// inside it is the shell's own last-known directory, not a claim the operand
// made, and it is not stat()ed: a directory removed under the shell would fail
// the check and `cd ..` from it would be refused, where bash, dash and zsh all go
// to the surviving parent (#273 B-9). The chdir still decides whether the result
// exists.
bool canonicalize_logical(std::string_view path, tl::string& out, tl::string& offender,
                          size_t trusted = 0) {
	tl::vector<std::string_view> parts;
	// The check is only meaningful for an ABSOLUTE path, which is all cd hands over:
	// curpath has PWD prepended before it gets here. A relative path would be
	// stat()ed against the process's real directory, which under -L is not where the
	// shell believes it is.
	const bool absolute = !path.empty() && path[0] == '/';
	size_t at = 0;
	while (at <= path.size()) {
		const size_t slash = path.find('/', at);
		const std::string_view part = path.substr(
			at, slash == std::string_view::npos ? std::string_view::npos : slash - at);
		if (part == "..") {
			if (!parts.empty()) {
				tl::string prefix;
				if (absolute) {
					for (const auto& kept : parts) {
						prefix += '/';
						prefix.append(kept);
					}
				}
				// The shell's own PWD is not checked: see the note above the function.
				const bool own = prefix.size() <= trusted &&
					path.compare(0, prefix.size(), prefix) == 0 &&
					(prefix.size() == path.size() || path[prefix.size()] == '/');
				if (absolute && !own) {
					struct stat info{};
					if (::stat(prefix.c_str(), &info) != 0) {
						offender = std::move(prefix);
						return false;
					}
					if (!S_ISDIR(info.st_mode)) {
						// stat SUCCEEDED, so errno still holds whatever the last failed call
						// left there; the diagnostic has to name which of the two happened.
						errno = ENOTDIR;
						offender = std::move(prefix);
						return false;
					}
				}
				parts.pop_back();
			}
		} else if (!part.empty() && part != ".") {
			parts.push_back(part);
		}
		if (slash == std::string_view::npos)
			break;
		at = slash + 1;
	}
	tl::string joined;
	for (const auto& part : parts) {
		joined += '/';
		joined.append(part);
	}
	if (joined.empty())
		out.assign("/");
	else
		out = std::move(joined);
	return true;
}

// POSIX `cd` step 5: a relative operand whose first component is neither `.` nor
// `..` is looked up in $CDPATH, left to right, and the FIRST entry under which it
// names a directory wins.
//
// An EMPTY entry means the current directory, and it is the one match whose result
// is NOT written to standard output - which is the half shells get wrong. A
// literal `.` entry prints and an empty one does not; cd-p.tst asserts both
// ('found in dot cd path' expects the line, 'found in empty cd path' expects no
// line), and they differ in nothing else.
//
// Returns true when an entry matched: `out` is the concatenated path and
// `announce` says whether the new directory must be printed.
bool search_cdpath(const shell_state& state, std::string_view operand,
                   tl::string& out, bool& announce) {
	// The FIRST COMPONENT, not the first character: `.hidden` is an ordinary name
	// that CDPATH is searched for, while `./hidden` and `..` are not.
	const size_t slash = operand.find('/');
	const std::string_view first = operand.substr(
		0, slash == std::string_view::npos ? std::string_view::npos : slash);
	if (first == "." || first == "..")
		return false;

	std::string_view cdpath;
	if (!state.lookup("CDPATH", cdpath) || cdpath.empty())
		return false;

	size_t at = 0;
	while (at <= cdpath.size()) {
		const size_t colon = cdpath.find(':', at);
		const std::string_view entry = cdpath.substr(
			at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
		tl::string candidate{entry.empty() ? std::string_view{"."} : entry};
		candidate += '/';
		candidate.append(operand);
		struct stat info{};
		if (::stat(candidate.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
			out = std::move(candidate);
			// zsh is silent for a `.` entry too, which dash and bash announce.
			const emulation shell = state.current_emulation().shell;
			announce = !entry.empty() &&
			           !((entry == "." || entry == "./") &&
			             (shell == emulation::zsh || shell == emulation::lesh));
			return true;
		}
		if (colon == std::string_view::npos)
			break;
		at = colon + 1;
	}
	return false;
}

// zsh's cdablevars: `cd name/rest`, when `name/rest` is no directory here,
// is `cd $name/rest` - a named directory (#444), or a variable whose value is
// an absolute path, which is what zsh's getnameddir accepts. True when it rewrote `curpath`.
[[gnu::noinline]] bool cdable_variable(const shell_state& state, std::string_view operand,
                                       tl::string& curpath) {
	struct stat info{};
	if (::stat(curpath.c_str(), &info) == 0 && S_ISDIR(info.st_mode))
		return false;
	const size_t slash = operand.find('/');
	const std::string_view name = operand.substr(0, slash);
	std::string_view value;
	if (!state.named_directory_of(name, value))
		return false;
	tl::string rewritten{value};
	if (slash != std::string_view::npos)
		rewritten.append(operand.substr(slash));
	curpath = std::move(rewritten);
	return true;
}

// A pushd, popd or dirs diagnostic: `popd: message`, or zsh's
// `(eval):popd:3: message` under zshdiagnostics.
__attribute__((format(printf, 3, 4)))
void stack_complain(const shell_state& state, std::string_view who, const char* fmt, ...) {
	std::va_list args;
	va_start(args, fmt);
	if (state.opts().on(zsh_opt::opt::zshdiagnostics))
		write_zsh_prefix(stderr, who);
	else {
		write_diagnostic_prefix(stderr);
		std::fprintf(stderr, "%.*s: ", static_cast<int>(who.size()), who.data());
	}
	write_visible(stderr, fmt, args);
	va_end(args);
	std::fputc('\n', stderr);
}

// `+N` counts from the top (0 is the working directory), `-N` from the bottom.
// The index into the WHOLE stack, top included, or -1 when `arg` is not one or
// is out of range; `is_index` says whether it was spelled as one at all.
// zsh's pushdminus trades the two.
long stack_index(const shell_state& state, std::string_view arg, size_t whole, bool& is_index) {
	is_index = arg.size() >= 2 && (arg[0] == '+' || arg[0] == '-') &&
	           arg.find_first_not_of("0123456789", 1) == std::string_view::npos;
	if (!is_index)
		return -1;
	const numeric_result parsed = parse_integer(arg.substr(1), numeric_site::dir_stack_index);
	if (parsed.status != numeric_parse::ok || static_cast<uint64_t>(parsed.value) >= whole)
		return -1;
	const auto n = static_cast<size_t>(parsed.value);
	const bool from_top = (arg[0] == '+') != state.opts().on(zsh_opt::opt::pushdminus);
	return from_top ? static_cast<long>(n) : static_cast<long>(whole - 1 - n);
}

// The push itself: `dir` goes on top of the stack.
void push_directory(shell_state& state, const tl::string& dir) {
	auto& stack = state.directory_stack();
	stack.insert(stack.begin(), dir);
}

// zsh's pushdignoredups, as its cd_new_pwd applies it after every move cd,
// pushd and popd make, once the stack has settled: the first entry naming the
// new working directory leaves the stack. Only that one - a stack that held
// copies before the option was set keeps the rest, as zsh's does.
void drop_pwd_copy(shell_state& state, std::string_view pwd) {
	if (!state.opts().on(zsh_opt::opt::pushdignoredups)) [[likely]]
		return;
	auto& stack = state.directory_stack();
	for (size_t k = 0; k < stack.size(); ++k) {
		if (stack[k] == pwd) {
			stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(k));
			return;
		}
	}
}

// The same for pushd and popd, which read the new directory back.
void drop_pwd_copy(shell_state& state) {
	if (state.opts().on(zsh_opt::opt::pushdignoredups)) [[unlikely]]
		drop_pwd_copy(state, state.logical_working_directory());
}

// A word cd takes as a stack entry, `+N` or `-N`, unless posixcd.
bool is_stack_word(const char* word) noexcept {
	return (word[0] == '+' || word[0] == '-') && word[1] != '\0' &&
	       std::strspn(word + 1, "0123456789") == std::strlen(word + 1);
}

// `cd` itself. `stack_move` is pushd's and popd's own move, which autopushd
// leaves alone: they keep the stack themselves.
builtin_result cd_to(shell_state& state, char** argv, bool stack_move, const char* who = "cd") {
	// zsh's `cd +N` and `cd -N` (#415): an entry of the directory stack, unless
	// posixcd (on in the sh, ksh and bash presets), where `+1` is a pathname
	// and `-1` an option as POSIX has it. A `-N` among the option words ends
	// them, as zsh's parse skips an invalid option: it is hidden from the
	// parser for the one call, and then it is the operand.
	const bool stack_words = !stack_move && !state.opts().on(zsh_opt::opt::posixcd);
	char** stack_word = nullptr;
	if (stack_words) {
		for (char** w = argv + 1; *w != nullptr && (*w)[0] == '-' && (*w)[1] != '\0'; ++w) {
			if (std::strcmp(*w, "--") == 0)
				break;
			if (is_stack_word(*w)) {
				stack_word = w;
				break;
			}
		}
	}
	char* const hidden = stack_word != nullptr ? *stack_word : nullptr;
	if (stack_word != nullptr)
		*stack_word = nullptr;
	// cd-p.tst's 'the last option wins' is `cd -P -L -PL`, whose answer is -L; the
	// table is shared in shape with `pwd`, which has the same pair and the same
	// tie-break, and differs only by the row for -e.
	const auto parsed = args::parse(kCd, argv);
	if (stack_word != nullptr)
		*stack_word = hidden;
	if (parsed.err)
		return {report_option_error(who, parsed.err)};
	// zsh words a failed cd as it words every failed call, and answers 1.
	const bool zsh_words = state.opts().on(zsh_opt::opt::zshdiagnostics);
	// 2 in sh, dash's; 1 in bash.
	const int failure = state.current_emulation().shell == emulation::bash ? 1 : 2;
	const auto failed = [zsh_words, failure, who](std::string_view subject, int error) -> builtin_result {
		if (zsh_words) {
			report_zsh_errno(who, error, subject);
			return {1};
		}
		report("cd: %.*s: %s", static_cast<int>(subject.size()), subject.data(),
		       std::strerror(error));
		return {failure};
	};
	cd_mode mode = resolved(parsed.opts.mode, state);
	const bool require_pwd = parsed.opts.require_pwd;
	// The untouched operand tail, as an index into the caller's own argv.
	const size_t at = static_cast<size_t>(parsed.rest - argv);

	// At most ONE operand. dash takes the first and ignores the rest in silence,
	// which turns `cd my dir` - an unquoted pathname with a space in it - into a
	// successful cd to `my`. A wrong answer with no diagnostic is the failure mode
	// this project keeps paying for, so this diverges from the reference
	// deliberately (ADR-0001 wants the divergence in writing, and #46 carries it):
	// POSIX's synopsis takes one operand, bash, ksh, yash and zsh all diagnose a
	// second, dash is the outlier, and cd-p.tst asserts nothing either way.
	//
	// zsh's `cd OLD NEW` is $PWD with NEW for OLD.
	const bool like_zsh = state.like_zsh();
	const char* const replacement = like_zsh && argv[at] != nullptr ? argv[at + 1] : nullptr;
	if (replacement != nullptr) [[unlikely]] {
		if (zsh_refuses_count(state, who, parsed.rest, 0, 2))
			return kZshRefused;
	} else if (argc_of(argv) - at > 1) {
		report("cd: too many operands");
		return {2};
	}

	tl::string operand;       // what the user asked for, for the diagnostic
	tl::string curpath;       // POSIX's curpath, which may come from CDPATH
	bool announce = false;     // POSIX: some forms WRITE the new directory
	long from_stack = -1;      // `cd ±N`: the entry, the working directory being 0
	if (replacement != nullptr) [[unlikely]] {
		const std::string_view old{argv[at]};
		const tl::string here = state.logical_working_directory();
		const size_t found = here.view().find(old);
		if (found == std::string_view::npos) {
			report_zsh(who, "string not in pwd: %s", argv[at]);
			return kZshRefused;
		}
		operand.assign(here.view().substr(0, found));
		operand += replacement;
		operand.append(here.view().substr(found + old.size()));
		curpath = operand;
		announce = state.interactive();
	} else if (argv[at] != nullptr && stack_words && is_stack_word(argv[at])) [[unlikely]] {
		// pushd's own index, pushdminus and all; zsh's words when there is no
		// such entry, and its 1.
		bool is_index = false;
		const auto& stack = state.directory_stack();
		from_stack = stack_index(state, argv[at], stack.size() + 1, is_index);
		if (from_stack < 0) {
			stack_complain(state, who, "no such entry in dir stack");
			return {1};
		}
		operand = from_stack == 0 ? state.logical_working_directory()
		                          : stack[static_cast<size_t>(from_stack - 1)];
		curpath = operand;
		// zsh writes where the entry took it, at a prompt only.
		announce = state.interactive();
	} else if (argv[at] == nullptr) {
		std::string_view home;
		if (!state.lookup("HOME", home) || home.empty()) {
			// zsh stays where it is.
			if (like_zsh)
				return {0};
			report("cd: HOME not set");
			return {failure};
		}
		operand.assign(home);
		curpath = operand;
	} else if (std::strcmp(argv[at], "-") == 0) {
		std::string_view previous;
		if (!state.lookup("OLDPWD", previous) || previous.empty()) {
			if (like_zsh)
				return {0};
			report("cd: OLDPWD not set");
			return {failure};
		}
		operand.assign(previous);
		curpath = operand;
		announce = true;   // POSIX: `cd -` prints where it went
	} else {
		operand = argv[at];
		// chdir("") is ENOENT and POSIX gives cd no special case for an empty
		// operand. Both of the paths below would answer wrongly: joining it onto PWD
		// succeeds as a no-op, and searching CDPATH for it finds every entry, so
		// `CDPATH=/x; cd ''` would land in /x. dash succeeds here; cd-p.tst's 'empty
		// operand' asserts the failure, and #46 records the divergence.
		if (operand.empty()) {
			if (like_zsh)
				return {0};
			report("cd: : %s", std::strerror(ENOENT));
			return {failure};
		}
		curpath = operand;
		if (operand[0] != '/') {
			tl::string found;
			if (search_cdpath(state, operand, found, announce))
				curpath = std::move(found);
			else if (state.opts().on(zsh_opt::opt::cdablevars)) [[unlikely]]
				announce = cdable_variable(state, operand, curpath) && state.interactive();
		}
	}

	// The PREVIOUS logical directory, copied out before anything is written back:
	// it becomes OLDPWD, and it is what a relative curpath extends. Step 8 joins
	// onto the LOGICAL PWD rather than onto the real path, which is what makes `cd
	// link` then `cd ..` return where the user came from.
	//
	// It is the name shell_state remembers rather than a reading of $PWD, and #51 is
	// why: a $PWD that does not name the current directory - what `readonly PWD; cd
	// sub` leaves behind - would make every relative operand resolve against a
	// directory the shell is not in.
	const emulation shell = state.current_emulation().shell;
	const tl::string previous_pwd = state.logical_working_directory();
	// bash alone makes OLDPWD of whatever $PWD holds.
	tl::string old_pwd;
	if (shell == emulation::bash) {
		std::string_view pwd;
		(void)state.lookup("PWD", pwd);
		old_pwd.assign(pwd);
	} else {
		old_pwd = previous_pwd;
	}
	if (previous_pwd.empty() && (curpath.empty() || curpath[0] != '/')) {
		// No directory to extend a relative operand onto: getcwd failed (the
		// directory was removed) and PWD offers no absolute name. Joining onto ""
		// would resolve against `/` - the one answer that must never come out of
		// `cd ..` (#273 B-9). dash refuses here too.
		return failed(operand, errno ? errno : ENOENT);
	}
	size_t trusted = 0;
	tl::string given;  // a relative path, before it is joined
	if (curpath.empty() || curpath[0] != '/') {
		trusted = previous_pwd.size();
		given = curpath;
		tl::string joined = previous_pwd;
		joined += '/';
		joined += curpath;
		curpath = std::move(joined);
	}
	// zsh's chasedots: a `..` is the physical parent, so a path holding one
	// is resolved by the kernel.
	if (mode == cd_mode::logical && state.opts().on(zsh_opt::opt::chasedots)) [[unlikely]] {
		const std::string_view path{curpath};
		for (size_t dots = path.find(".."); dots != std::string_view::npos;
		     dots = path.find("..", dots + 2)) {
			if ((dots == 0 || path[dots - 1] == '/') &&
			    (dots + 2 == path.size() || path[dots + 2] == '/')) {
				mode = cd_mode::physical;
				break;
			}
		}
	}

	tl::string next_pwd;
	bool pwd_unknown = false;
	// A directory renamed while the shell stands in it: the joined path leads
	// nowhere, and zsh and bash then take the operand as the kernel does. dash's
	// `cd` fails, but its -P never joins.
	const bool dash = shell == emulation::sh;
	const auto move_as_given = [&] {
		if (given.empty() || dash || ::chdir(given.c_str()) != 0)
			return false;
		next_pwd = shell_state::physical_working_directory();
		if (next_pwd.empty())
			next_pwd = shell == emulation::bash ? curpath : previous_pwd;
		return true;
	};
	// -s: every part of the path that was given is a directory of its own.
	if (parsed.opts.no_links) [[unlikely]] {
		tl::string path;
		tl::string offender;
		if (!canonicalize_logical(curpath, path, offender, trusted))
			return failed(operand, errno);
		const std::string_view text = path.view();
		size_t from = 0;
		if (trusted != 0 && text.starts_with(previous_pwd.view()) &&
		    (text.size() == previous_pwd.size() || text[previous_pwd.size()] == '/'))
			from = previous_pwd.size();
		else if (trusted != 0 && previous_pwd.view().starts_with(text))
			from = text.size();
		while (from < text.size()) {
			from = std::min(text.find('/', from + 1), text.size());
			struct ::stat found{};
			const tl::string part{text.substr(0, from)};
			if (::lstat(part.c_str(), &found) != 0)
				return failed(operand, errno);
			if (!S_ISDIR(found.st_mode))
				return failed(operand, ENOTDIR);
		}
	}
	if (mode == cd_mode::physical) {
		// -P: the kernel does the resolving, and PWD is read BACK from it. That is
		// the whole difference - by the time getcwd answers, every symlink in curpath
		// is gone. No lexical canonicalization runs, because POSIX's step 10 is -L's
		// alone: `cd -P link/..` must land where the LINK's parent is, not where the
		// text says.
		// chdir(2) itself, not std::filesystem::current_path, which is the
		// same call behind an error_code and a libc++ import (#357).
		if (state.note_cwd_change(curpath.view()))
			return {0};
		if (::chdir(dash && !given.empty() ? given.c_str() : curpath.c_str()) != 0) {
			if (const int error = errno; !move_as_given())
				return failed(operand, error);
		} else {
			next_pwd = shell_state::physical_working_directory();
		}
		if (next_pwd.empty()) {
			// The directory DID change and only its name is unknown, so this is not a
			// failed cd: PWD gets the best answer available and the status is decided at
			// the end, where -e is honoured.
			next_pwd = dash && !given.empty() ? previous_pwd : curpath;
			pwd_unknown = true;
		}
	} else {
		tl::string offender;
		const bool walks = canonicalize_logical(curpath, next_pwd, offender, trusted);
		const int why = errno;
		// The CANONICAL path is what gets chdir'd, not the operand: under -L the two
		// name different directories whenever a symlink and a `..` meet, and PWD has
		// to describe the one the shell actually moved to.
		if (state.note_cwd_change(next_pwd.view()))
			return {0};
		if (!walks || ::chdir(next_pwd.c_str()) != 0) {
			const int error = walks ? errno : why;
			if (!move_as_given())
				return failed(walks || zsh_words ? std::string_view{operand}
				                                 : std::string_view{offender}, error);
		}
	}
	state.set_working_directory(next_pwd);

	// POSIX: `cd -`, and a cd resolved through a NON-EMPTY CDPATH entry, write the
	// new working directory to standard output. `pwd` is not enough for a script to
	// find out where a CDPATH search landed it - that is what the rule is for.
	// zsh writes it at a prompt only, unless posixcd.
	if (announce && (state.interactive() || !like_zsh || state.opts().on(zsh_opt::opt::posixcd))) {
		// Into a layered `$( )`'s capture when one is running (#331 phase 3).
		output_sink out{state.captured_output()};
		out.put(std::string_view{next_pwd.data(), next_pwd.size()});
		out.put('\n');
	}

	// PWD and OLDPWD are part of cd's contract, not a nicety: scripts read them.
	// A readonly PWD makes cd FAIL after the directory has already changed, which
	// is what dash does too - the chdir is not undone, but the shell says that the
	// variable no longer describes where it is.
	int status = 0;
	if ((!old_pwd.empty() || shell == emulation::bash) && !state.set_exported("OLDPWD", old_pwd)) {
		shell_state::report_readonly("cd", "OLDPWD");
		status = 2;
	}
	if (!state.set_exported("PWD", next_pwd)) {
		shell_state::report_readonly("cd", "PWD");
		status = 2;
	}
	// POSIX -e, and the one cd failure that is not 2: the shell DID move and only
	// cannot say where, which a script asks about precisely because it is not the
	// same as not having moved.
	if (status == 0 && pwd_unknown && require_pwd)
		status = 1;
	// zsh's autopushd: a cd pushes the directory it left, as pushd would.
	const bool auto_push = state.opts().on(zsh_opt::opt::autopushd);
	if (from_stack >= 0) [[unlikely]] {
		// `cd ±N` takes its entry out of the stack. zsh's bin_cd puts the old
		// directory on top first and, without autopushd, takes the top off
		// again afterwards: for `+0`, whose entry IS that old directory, what
		// leaves is the entry below it.
		auto& stack = state.directory_stack();
		if (from_stack > 0)
			stack.erase(stack.begin() + (from_stack - 1));
		if (auto_push) {
			if (from_stack > 0 && !previous_pwd.empty())
				push_directory(state, previous_pwd);
		} else if (from_stack == 0 && !stack.empty()) {
			stack.erase(stack.begin());
		}
	} else if (!stack_move && !previous_pwd.empty() && auto_push) [[unlikely]] {
		push_directory(state, previous_pwd);
	}
	if (!stack_move)
		drop_pwd_copy(state, next_pwd);
	// THE TERMINAL HEARS IT (#405): OSC 7 from the line editor's host, now
	// rather than at the next prompt. A script's host has nobody to tell.
	// Not from inside a layer: the directory is the layer's, and is put back.
	if (state.interactive() && !pwd_unknown && state.layer_depth() == 0) [[unlikely]]
		state.cooperation().on_directory_changed(std::string_view{next_pwd.data(), next_pwd.size()});
	// `chpwd` and `chpwd_functions` (#368), in every shell and not only at a
	// prompt, as zsh runs them from cd itself - `cd .` included, `cd -q` not.
	// Their status is not cd's, unless the shell is leaving from inside one.
	// One flag test when there are none.
	if (!parsed.opts.quiet && state.has_hook(shell_state::hook_function::chpwd)) [[unlikely]] {
		std::fflush(stdout);
		if (state.run_hook(shell_state::hook_function::chpwd))
			return {state.last_status()};
	}
	return {status};
}

// bash's `NAME: too many arguments`, for a builtin of at most one operand.
[[nodiscard]] bool bash_refuses_count(const shell_state& state, const char* who,
                                      char* const* operands) {
	if (operands[0] == nullptr || operands[1] == nullptr ||
	    state.current_emulation().shell != emulation::bash)
		return false;
	report("%s: too many arguments", who);
	return true;
}
constexpr builtin_result kBashDiscards{2, control_flow::exit_shell, 1, failure_kind::discards};

builtin_result builtin_cd(shell_state& state, char** argv) {
	return cd_to(state, argv, false, std::strcmp(argv[0], "chdir") == 0 ? "chdir" : "cd");
}

// --- test and [ --------------------------------------------------------------
//
// POSIX gives `test` a table of primaries AND, before it, explicit rules for
// argument counts of 0 through 4. The COUNT RULES COME FIRST, and that ordering is
// the whole difficulty of this utility: `test "$x"` with x set to `-n` is a
// one-argument test of a non-empty string, not a `-n` missing its operand, and an
// implementation that matches operators before counting arguments gets it wrong.
// Everything below is written in that order for that reason.

// What went wrong, so the diagnostic can name the operand. dash's wording, since
// dash is the differential reference for the floor.
struct test_failure {
	const char* message = nullptr;   // nullptr while nothing has failed
	std::string_view token;          // the operand to name, when there is one
	// Arguments left over after a whole expression: zsh's `too many arguments`.
	bool leftover = false;
};

// The message of a `-v` whose subscript met an error zsh ends the evaluation for;
// it is already reported.
constexpr char kTestAborted[] = "";

// The shell a running `test` asks: `-v`, which dash does not have, and zsh's
// readings of an operator with no operand. Set for the one call.
shell_state* t_test_shell = nullptr;
bool t_test_zsh = false;

// `-v NAME` and `-v NAME[SUBSCRIPT]`.
bool test_variable(shell_state& state, std::string_view text, test_failure& fail) {
	if (text.empty())
		return false;
	if (t_test_zsh && !shell_name::is(text)) [[unlikely]] {
		bool aborted = false;
		const bool set = state.is_variable_set(text, aborted);
		if (aborted)
			fail.message = kTestAborted;
		return set;
	}
	if (text == "_" && t_test_zsh)
		return true;
	std::string_view name = text;
	std::string_view subscript;
	if (const size_t open = text.find('['); open != std::string_view::npos) {
		if (text.back() != ']')
			return false;
		name = text.substr(0, open);
		subscript = text.substr(open + 1, text.size() - open - 2);
	}
	std::string_view ignored;
	const bool array = state.is_array(name);
	if (subscript.data() == nullptr) {
		if (name[0] >= '0' && name[0] <= '9') {
			const numeric_result n = parse_integer(name, numeric_site::arithmetic_literal);
			return n.status == numeric_parse::ok &&
			       static_cast<uint64_t>(n.value) <= state.positional_count();
		}
		// bash asks an array for its element 0.
		if (array && !t_test_zsh)
			return state.is_hash(name) ? state.lookup_key(name, "0", ignored)
			                           : state.has_element(name, 0);
		return array || state.lookup(name, ignored) || (name.size() == 1 && !shell_name::is(name));
	}
	// The key as the subscript spells it: a parameter, or the text.
	const auto key = [&state](std::string_view raw) {
		if (raw.size() < 2 || raw[0] != '$')
			return raw;
		std::string_view inner = raw.substr(1);
		if (inner.size() > 2 && inner.front() == '{' && inner.back() == '}')
			inner = inner.substr(1, inner.size() - 2);
		std::string_view value;
		return shell_name::is(inner) && state.lookup(inner, value) ? value : raw;
	};
	if (state.is_hash(name))
		return state.lookup_key(name, key(subscript), ignored);
	if (subscript == "@" || subscript == "*")
		return array || state.lookup(name, ignored);
	arithmetic_result r;
	evaluate_into(key(subscript), state, state.arithmetic_mode(), r);
	if (!r.ok)
		return false;
	const bool ksh = state.opts().on(zsh_opt::opt::ksharrays);
	const bool scalar = !array && state.lookup(name, ignored);
	if (!array && !scalar)
		return false;
	const int64_t subscript_at = zsh_opt::subscript_index(r.value, ksh);
	const int64_t at = scalar ? zsh_opt::index_named(subscript_at, 0)
	                          : state.element_index(name, subscript_at);
	if (at < 0 && state.opts().on(zsh_opt::opt::basharrays))
		report("%.*s: bad array subscript", static_cast<int>(name.size()), name.data());
	return scalar ? at == 0 : state.has_element(name, at);
}

bool is_test_unary(std::string_view op) {
	// POSIX's unary primaries, plus `-G`, `-O` and `-k`, which dash also accepts.
	// `-N` is deliberately absent: dash rejects it, and accepting it here would
	// make `test -N f` differ from the reference for no standard's sake.
	if (op.size() != 2 || op[0] != '-')
		return false;
	switch (op[1]) {
		case 'b': case 'c': case 'd': case 'e': case 'f': case 'g': case 'h':
		case 'k': case 'L': case 'n': case 'O': case 'G': case 'p': case 'r':
		case 'S': case 's': case 't': case 'u': case 'w': case 'x': case 'z':
			return true;
		// zsh's and bash's: a variable, and a file modified since it was read.
		case 'v': case 'N': return t_test_shell != nullptr;
		// bash's `test -o NAME`: an option that is on.
		case 'o': return t_test_shell != nullptr && !t_test_zsh;
		// bash's `-a FILE` is `-e FILE`.
		case 'a': return t_test_shell != nullptr && !t_test_zsh;
		default: return false;
	}
}

bool is_test_binary(std::string_view op) {
	// `<` and `>` are not POSIX primaries; dash has them, and a shell script that
	// reaches the builtin with them would otherwise get "unexpected operator" where
	// the reference answers.
	// zsh and bash read `==` as `=`.
	switch (op.size()) {
		case 1: return op[0] == '=' || op[0] == '<' || op[0] == '>';
		case 2: return op[1] == '=' && (op[0] == '!' || (op[0] == '=' && t_test_shell != nullptr));
		case 3:
			return op == "-eq" || op == "-ne" || op == "-lt" || op == "-le" || op == "-gt" ||
			       op == "-ge" || op == "-nt" || op == "-ot" || op == "-ef";
		default: return false;
	}
}

// dash's `getn`: optional sign, decimal digits, blanks either side, and nothing
// else - all four of which the `test_operand` row of the numeric policy table now
// carries, so the tolerances are stated where every site's are and not buried in
// a loop here (#63). Overflow is an error rather than a wrap, because
// `test 99999999999999999999 -eq 1` must report `Illegal number` rather than
// compare a truncated value.
bool test_integer(std::string_view text, int64_t& out) {
	const numeric_result parsed = parse_integer(text, numeric_site::test_operand);
	if (parsed.status != numeric_parse::ok)
		return false;
	// NEGATED IN THE UNSIGNED DOMAIN, which parse_integer does for every signed
	// site: -INT64_MIN has no int64_t to be, and the `test_operand` row
	// deliberately ADMITS the magnitude 2^63, so INT64_MIN is a legal operand -
	// dash, bash and zsh all compare `test -9223372036854775808 -eq 1` without
	// complaint - where negating the signed conversion of it was undefined
	// behaviour on the one value the range check exists to let through (#62).
	//
	// SATURATING WOULD BE THE WRONG SHAPE HERE, unlike arithmetic's over-large
	// literal (#59): `test` is comparing, not computing, so an operand it cannot
	// represent is a usage error and stays one - the false return above, which
	// reaches the caller as `Illegal number` and status 2, exactly as dash and bash
	// answer. A clamped operand would silently compare a number the script never
	// wrote. parse_integer hands back the clamp anyway; ignoring it is the policy.
	out = parsed.value;
	return true;
}

// An operand's text, NULs in it included (#471); the sh preset's has none.
std::string_view test_text(const char* word) noexcept {
	return t_test_shell != nullptr ? t_test_shell->argument(word) : std::string_view{word};
}

bool test_unary(std::string_view op, const char* operand, test_failure& fail) {
	const std::string_view text = test_text(operand);
	if (op == "-n")
		return !text.empty();
	if (op == "-z")
		return text.empty();
	if (op == "-t") {
		int64_t fd = 0;
		if (!test_integer(text, fd)) {
			if (!t_test_zsh)
				fail = {"Illegal number", text};
			return false;
		}
		// No descriptor is outside an int, and casting one there asked about a
		// different fd: 4294967296 + N truncated to N (#273).
		if (fd < 0 || fd > INT32_MAX)
			return false;
		return isatty(static_cast<int>(fd)) == 1;
	}
	if (op == "-v")
		return test_variable(*t_test_shell, text, fail);
	if (op == "-o")
		return is_bash_option_on(*t_test_shell, text);
	// -h and -L ask about the LINK, so they must not follow it; everything else
	// follows, which is why there are two stat calls rather than one.
	struct stat info {};
	if (op == "-h" || op == "-L")
		return lstat(operand, &info) == 0 && S_ISLNK(info.st_mode);
	if (op == "-r")
		return access(operand, R_OK) == 0;
	if (op == "-w")
		return access(operand, W_OK) == 0;
	if (op == "-x")
		return access(operand, X_OK) == 0;
	if (!stat_operand(operand, info))
		return false;
	if (op == "-e" || op == "-a")
		return true;
	if (op == "-b")
		return S_ISBLK(info.st_mode);
	if (op == "-c")
		return S_ISCHR(info.st_mode);
	if (op == "-d")
		return S_ISDIR(info.st_mode);
	if (op == "-f")
		return S_ISREG(info.st_mode);
	if (op == "-p")
		return S_ISFIFO(info.st_mode);
	if (op == "-S")
		return S_ISSOCK(info.st_mode);
	if (op == "-s")
		return info.st_size > 0;
	if (op == "-g")
		return (info.st_mode & S_ISGID) != 0;
	if (op == "-u")
		return (info.st_mode & S_ISUID) != 0;
	if (op == "-k")
		return (info.st_mode & S_ISVTX) != 0;
	if (op == "-O")
		return info.st_uid == geteuid();
	if (op == "-G")
		return info.st_gid == getegid();
	if (op == "-N") {
#if defined(__APPLE__)
		const timespec &read = info.st_atimespec, &written = info.st_mtimespec;
#else
		const timespec &read = info.st_atim, &written = info.st_mtim;
#endif
		return read.tv_sec < written.tv_sec ||
		       (read.tv_sec == written.tv_sec && read.tv_nsec <= written.tv_nsec);
	}
	fail = {"unexpected operator", op};
	return false;
}

bool test_binary(const char* left, std::string_view op, const char* right,
                 bool newer_than_missing, test_failure& fail) {
	const std::string_view a = test_text(left);
	const std::string_view b = test_text(right);
	if (op.size() < 3) {
		if (op == "=" || op == "==")
			return a == b;
		if (op == "!=")
			return a != b;
		return op == "<" ? a < b : a > b;
	}
	if (op == "-nt" || op == "-ot" || op == "-ef") {
		struct stat first {};
		struct stat second {};
		const bool have_first = stat_operand(left, first);
		const bool have_second = stat_operand(right, second);
		// `-ef` asks whether two pathnames name the SAME file, and a pathname that
		// names nothing names nothing in common with anything.
		if (op == "-ef")
			return have_first && have_second && first.st_dev == second.st_dev &&
			       first.st_ino == second.st_ino;
		// A file that does not exist has no modification time. With
		// `newerthanmissing` (#329: the sh, ksh and bash presets) a file that does
		// exist is newer than one that is not there: `test XXXXX -ot newer` is
		// TRUE and `test newer -nt XXXXX` is TRUE, which is what test-p.tst and
		// POSIX.1-2024 assert and what bash and ksh93 answer. Without it (the lesh
		// and zsh presets) either missing operand is false, as in zsh and dash -
		// so `[ out -nt in ]` with no `out` yet says there is nothing to rebuild,
		// the cost decision D7 accepted for zsh parity. Two missing operands are
		// neither newer nor older than each other either way.
		if ((!have_first || !have_second) && !newer_than_missing)
			return false;
		if (!have_first && !have_second)
			return false;
		if (!have_first)
			return op == "-ot";
		if (!have_second)
			return op == "-nt";
		// Nanoseconds, as bash, dash and zsh compare: two files written in the same
		// second are still ordered (#273).
		const auto mtime = [](const struct stat& s) {
#if defined(__APPLE__)
			const timespec& t = s.st_mtimespec;
#else
			const timespec& t = s.st_mtim;
#endif
			return std::pair{static_cast<int64_t>(t.tv_sec), static_cast<int64_t>(t.tv_nsec)};
		};
		if (op == "-nt")
			return mtime(first) > mtime(second);
		return mtime(first) < mtime(second);
	}
	int64_t x = 0;
	int64_t y = 0;
	// zsh reads an empty operand as 0.
	if (!test_integer(a, x) && !(t_test_zsh && a.empty())) {
		fail = {"Illegal number", a};
		return false;
	}
	if (!test_integer(b, y) && !(t_test_zsh && b.empty())) {
		fail = {"Illegal number", b};
		return false;
	}
	if (op == "-eq") return x == y;
	if (op == "-ne") return x != y;
	if (op == "-lt") return x < y;
	if (op == "-le") return x <= y;
	if (op == "-gt") return x > y;
	return x >= y;  // -ge, the only one left
}

// The POSIX count rules for one and two arguments, used by the three- and
// four-argument rules too - which is why they are functions rather than inline
// branches: `test ! ! ""` is the two-argument rule applied inside the three.
bool test_one(const char* arg) { return !test_text(arg).empty(); }

bool test_two(char** args, test_failure& fail) {
	const std::string_view op{args[0]};
	if (op == "!")
		return !test_one(args[1]);
	if (is_test_unary(op))
		return test_unary(op, args[1], fail);
	// `x -a` and `x -o`: nothing after it, which is false.
	const std::string_view last{args[1]};
	if ((last == "-a" || last == "-o") && (t_test_zsh || op == "-a" || op == "-o"))
		return last == "-o" && !op.empty();
	if (op == "(" && last == ")")
		return false;
	fail = {"unexpected operator", op};
	return false;
}

[[nodiscard]] bool joins_tests(const char* word) noexcept {
	return word[0] == '-' && (word[1] == 'a' || word[1] == 'o') && word[2] == '\0';
}

// How deep `(` may nest in a `test` expression (#271 B-4). Each level is four
// frames - expression, and, negation, primary - measured at 176 bytes in release
// and 2,656 under ASan, so 1,024 levels is 0.2 MB and 2.7 MB against the 8 MB
// main stack of `lesh -c`, the smallest this runs on. No script nests a `test`
// expression a tenth as deep.
constexpr int kMaxTestNesting = 1024;

// The expression grammar, for more than four arguments and for the counts POSIX
// leaves unspecified. Only reached after the count rules have had their say.
//
//   expression := and ( -o and )*
//   and        := negation ( -a negation )*
//   negation   := `!` negation | primary
//   primary    := `(` expression `)` | unary operand | operand binary operand
//                | operand
struct test_parser {
	char** args = nullptr;
	size_t count = 0;
	size_t at = 0;
	bool newer_than_missing = true;  // the shell's newerthanmissing (#329)
	test_failure fail;
	// Open parentheses. See kMaxTestNesting.
	int depth = 0;
	// The operand here is read for its form alone: `-v` evaluates a subscript, and
	// zsh leaves that out as `||` would.
	bool settled = false;

	[[nodiscard]] std::string_view peek() const {
		return at < count ? std::string_view{args[at]} : std::string_view{};
	}
	[[nodiscard]] bool done() const { return at >= count; }

	bool parse_expression() {
		bool value = parse_and();
		while (!fail.message && peek() == "-o") {
			++at;
			// Not short-circuited: `test x -o BADOP y` must still report the operator,
			// and POSIX gives `test` no lazy evaluation to hide an error behind.
			const bool outer = std::exchange(settled, settled || value);
			const bool right = parse_and();
			settled = outer;
			value = value || right;
		}
		return value;
	}

	bool parse_and() {
		bool value = parse_negation();
		while (!fail.message && peek() == "-a") {
			++at;
			const bool outer = std::exchange(settled, settled || !value);
			const bool right = parse_negation();
			settled = outer;
			value = value && right;
		}
		return value;
	}

	// zsh: a `!` with nothing behind it to negate is a string (#347).
	[[nodiscard, gnu::noinline]] bool negates_nothing() const {
		return t_test_zsh && (at + 1 >= count || joins_tests(args[at + 1]));
	}

	// A run of `!` is a PARITY, counted rather than recursed on (#271 B-4): one
	// frame per `!` let 300,000 of them overflow the stack.
	bool parse_negation() {
		bool negate = false;
		while (peek() == "!") {
			if (negates_nothing())
				break;
			++at;
			negate = !negate;
		}
		return parse_primary() != negate;
	}

	bool parse_primary() {
		// After an `-a` or an `-o` with nothing behind it, false.
		if (done()) {
			const std::string_view before = at != 0 ? std::string_view{args[at - 1]} : std::string_view{};
			if (before != "-a" && before != "-o")
				fail = {"argument expected", {}};
			return false;
		}
		if (peek() == "(") {
			// A parenthesis IS a recursion, through the whole grammar - four frames
			// a level. Bounded so that a run of them is a diagnostic rather than
			// SIGSEGV (#271 B-4); see kMaxTestNesting.
			if (depth >= kMaxTestNesting || stack_room::low()) {
				fail = {"expression nested too deeply", {}};
				return false;
			}
			++at;
			++depth;
			const bool value = parse_expression();
			--depth;
			if (!fail.message && peek() != ")") {
				fail = {"closing paren expected", {}};
				return false;
			}
			++at;
			return value;
		}
		// A unary primary only when an operand follows it. Without that test, a
		// trailing `-n` would read past the end of the arguments.
		// zsh reads one before an `-a` or an `-o` that more follows as a string.
		const std::string_view next = at + 2 < count ? std::string_view{args[at + 1]} : std::string_view{};
		// One before a binary operator that more follows is that one's operand:
		// `1 -eq 1 -a -z != x`.
		if (is_test_unary(peek()) && at + 1 < count && !is_test_binary(next) &&
		    !(t_test_zsh && (next == "-a" || next == "-o"))) {
			const std::string_view op = peek();
			at += 2;
			return !(settled && op == "-v" && t_test_zsh) && test_unary(op, args[at - 1], fail);
		}
		char* const left = args[at++];
		if (!done() && is_test_binary(peek()) && at + 1 < count) {
			const std::string_view op = peek();
			at += 2;
			return test_binary(left, op, args[at - 1], newer_than_missing, fail);
		}
		// A bare operand is true when it is not the empty string. An operator here
		// is a syntax error rather than a string, which is what tells
		// `test 1 = 1 = 1` from `test = = =`.
		if (!done() && peek() != "-a" && peek() != "-o" &&
		    (is_test_binary(peek()) || is_test_unary(peek()))) {
			fail = {"unexpected operator", std::string_view{left}};
			return false;
		}
		return test_one(left);
	}
};

// The three-argument rule, which the four-argument rule applies inside itself:
// `test ! a = b` is `!` in front of the three-argument case, so this has to be one
// function rather than a branch.
bool test_three(char** args, bool newer_than_missing, test_failure& fail) {
	if (is_test_binary(args[1]))
		return test_binary(args[0], args[1], args[2], newer_than_missing, fail);
	if (args[0][0] == '!' && args[0][1] == '\0') {
		// zsh: `! -a !` is two strings (#347), and the first says something.
		if (joins_tests(args[1]) && t_test_zsh) [[unlikely]]
			return args[1][1] == 'o' || test_one(args[2]);
		return !test_two(args + 1, fail);
	}
	if (std::string_view{args[0]} == "(" && std::string_view{args[2]} == ")")
		return test_one(args[1]);
	// POSIX calls the rest of this case unspecified. The expression grammar is the
	// answer that agrees with dash on `test -a -a -a` and reports `test x bogus y`
	// rather than guessing.
	test_parser parser{args, 3, 0, newer_than_missing, {}};
	const bool value = parser.parse_expression();
	fail = parser.fail;
	if (!fail.message && !parser.done())
		fail = {"unexpected operator", parser.peek(), true};
	return value;
}

// `test`, and `[` with its closing bracket already removed.
//
// Status is 0 for true, 1 for false, and 2 for an ERROR - which is the difference
// this builtin exists to make: an unimplemented `test` returned 0, so
// `test 1 = 2` was indistinguishable from success (#35).
builtin_result run_test(std::string_view invoked_as, char** args, size_t count,
                        bool newer_than_missing, bool zsh_words) {
	test_failure fail;
	bool value = false;
	switch (count) {
		// POSIX: with no arguments, `test` is FALSE. Not an error.
		case 0: value = false; break;
		case 1: value = test_one(args[0]); break;
		case 2: value = test_two(args, fail); break;
		case 3: value = test_three(args, newer_than_missing, fail); break;
		case 4:
			if (std::string_view{args[0]} == "!") {
				value = !test_three(args + 1, newer_than_missing, fail);
			} else if (std::string_view{args[0]} == "(" &&
			           std::string_view{args[3]} == ")") {
				value = test_two(args + 1, fail);
			} else {
				test_parser parser{args, count, 0, newer_than_missing, {}};
				value = parser.parse_expression();
				fail = parser.fail;
				if (!fail.message && !parser.done())
					fail = {"unexpected operator", parser.peek(), true};
			}
			break;
		default: {
			test_parser parser{args, count, 0, newer_than_missing, {}};
			value = parser.parse_expression();
			fail = parser.fail;
			// Arguments left over are an error, not something to ignore: without this
			// `test 1 = 1 junk` would report the truth of its first three operands.
			if (!fail.message && !parser.done())
				fail = {"unexpected operator", parser.peek(), true};
			break;
		}
	}

	if (fail.message != nullptr) {
		if (fail.message == kTestAborted)
			return {1, control_flow::exit_shell, 1, failure_kind::aborts};
		// zsh's words for operands left over, `(eval):[:1: too many arguments`.
		if (zsh_words && fail.leftover)
			report_zsh(invoked_as, "too many arguments");
		else if (zsh_words && std::string_view{fail.message} == "Illegal number")
			report_zsh(invoked_as, "integer expression expected: %.*s",
			           static_cast<int>(fail.token.size()), fail.token.data());
		else if (fail.token.empty())
			report("%.*s: %s",
			       static_cast<int>(invoked_as.size()), invoked_as.data(),
			       fail.message);
		else
			report("%.*s: %.*s: %s",
			       static_cast<int>(invoked_as.size()), invoked_as.data(),
			       static_cast<int>(fail.token.size()), fail.token.data(),
			       fail.message);
		return {2};
	}
	return {value ? 0 : 1};
}

// --- the directory stack: `pushd`, `popd`, `dirs` (#347) ----------------------
//
// zsh's, which bash shares in the parts used here. The stack's top is the
// working directory and is never stored: state.directory_stack() holds the
// entries below it. Each move goes through `cd`, so CDPATH, -L's logical
// resolution and PWD/OLDPWD are cd's own, and a failed cd leaves the stack as
// it was. Silent in a script, as zsh is; an interactive shell prints the stack
// after a move unless pushdsilent is set. pushdminus, pushdtohome and
// pushdignoredups are read here too, autopushd by `cd`.
//
// B13whence's %prep runs `pushd whence.tmp/cwd` and `popd`. Cold builtins, so
// tl::string and std::vector are the plain tools.
namespace {

// `cd -q -- dir`, through the builtin itself.
// cd's own diagnostic stands; the status is zsh's 1 rather than cd's 2.
// Quiet, because zsh runs `chpwd` once the stack has moved too (#368): the
// caller runs it, through `moved_directory`.
// `letters` are pushd's and popd's own of cd's options.
builtin_result change_directory(shell_state& state, const tl::string& dir, const char* who = "cd",
                                std::string_view letters = {}) {
	char cd[] = "cd";
	char quiet[8] = "-q";
	letters.copy(quiet + 2, sizeof quiet - 3);
	char dashes[] = "--";
	tl::string target = dir;
	char* argv[] = {cd, quiet, dashes, target.data(), nullptr};
	return {cd_to(state, argv, true, who).status != 0 ? 1 : 0};
}

// The `-qsLP` of zsh's pushd and popd: past them, `at` is the operand. Any
// other word is one.
struct stack_options {
	char letters[5] = {};  // for cd, each letter once
	bool quiet = false;
};
stack_options read_stack_options(char** argv, size_t& at) {
	stack_options o;
	size_t n = 0;
	for (; argv[at] != nullptr && argv[at][0] == '-' && argv[at][1] != '\0'; ++at) {
		const std::string_view word{argv[at] + 1};
		if (word == "-") {
			++at;
			break;
		}
		if (word.find_first_not_of("qsLP") != std::string_view::npos)
			break;
		for (const char c : word) {
			o.quiet = o.quiet || c == 'q';
			if (c == 'L' || c == 'P')
				n = static_cast<size_t>(std::remove_if(o.letters, o.letters + n, [](char had) {
					return had == 'L' || had == 'P';
				}) - o.letters);
			if (std::string_view{o.letters, n}.find(c) == std::string_view::npos)
				o.letters[n++] = c;
		}
	}
	o.letters[n] = '\0';
	return o;
}

// Whether pushd and popd print the stack after a move: interactively, unless
// pushdsilent.
bool stack_announced(const shell_state& state) noexcept {
	static constexpr auto silent = static_cast<size_t>(zsh_opt::row("pushdsilent"));
	return state.interactive() && !state.zsh_option_on(silent);
}

// The status pushd and popd answer once they moved: 0, or the status the
// shell leaves with when `chpwd` exited it.
builtin_result moved_directory(shell_state& state) {
	if (state.has_hook(shell_state::hook_function::chpwd)) [[unlikely]] {
		std::fflush(stdout);
		if (state.run_hook(shell_state::hook_function::chpwd))
			return {state.last_status()};
	}
	return {0};
}

// One stack entry as `dirs` writes it: under $HOME as `~/...` unless `full`.
void put_directory(output_sink& out, std::string_view dir, const shell_state& state, bool full) {
	if (!full) {
		const directory_base base = state.directory_base_of(dir, state.home_directory());
		if (under_directory(dir, base.path)) {
			out.put('~');
			out.put(base.name);
			out.put(dir.substr(base.path.size()));
			return;
		}
	}
	out.put(dir);
}

void print_stack(shell_state& state, bool full) {
	output_sink out{state.captured_output()};
	put_directory(out, state.logical_working_directory(), state, full);
	for (const tl::string& dir : state.directory_stack()) {
		out.put(' ');
		put_directory(out, dir, state, full);
	}
	out.put('\n');
}

// --- bash's, which print the stack after every move -----------------------------

constexpr char kDirsUsage[] = "dirs: usage: dirs [-clpv] [+N] [-N]\n";
constexpr char kPushdUsage[] = "pushd: usage: pushd [-n] [+N | -N | dir]\n";
constexpr char kPopdUsage[] = "popd: usage: popd [-n] [+N | -N]\n";

builtin_result refuse_stack_word(const char* who, const char* word, const char* why,
                                 const char* usage) {
	report("%s: %s: %s", who, word, why);
	std::fputs(usage, stderr);
	return {2};
}

// `+N` counts from the top and `-N` from the bottom, of `count` entries. False
// when it is no number; `at` is `count` when there is no such entry.
bool read_stack_index(std::string_view word, size_t count, size_t& at) {
	const lesh::digit_run digits = lesh::scan_digits(word.substr(1), 10, INT32_MAX);
	if (word.size() < 2 || digits.consumed != word.size() - 1)
		return false;
	const auto n = static_cast<size_t>(digits.value);
	at = n >= count ? count : word[0] == '+' ? n : count - 1 - n;
	return true;
}

builtin_result no_stack_entry(const shell_state& state, const char* who, const char* word) {
	if (state.directory_stack().empty())
		report("%s: directory stack empty", who);
	else
		report("%s: %s: directory stack index out of range", who, word);
	return {1};
}

builtin_result moved_in_bash(shell_state& state) {
	print_stack(state, false);
	return {0};
}

builtin_result bash_dirs(shell_state& state, char** argv) {
	bool full = false, lines = false, numbered = false;
	const size_t count = state.directory_stack().size() + 1;
	size_t only = count;
	const char* asked = nullptr;
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word == "--")
			break;
		if (word == "-c") {
			state.directory_stack().clear();
			return {0};
		}
		if (word == "-l")
			full = true;
		else if (word == "-p")
			lines = true;
		else if (word == "-v")
			lines = numbered = true;
		else if (word[0] != '+' && word[0] != '-')
			return refuse_stack_word("dirs", argv[i], "invalid option", kDirsUsage);
		else if (!read_stack_index(word, count, only))
			return refuse_stack_word("dirs", argv[i], "invalid number", kDirsUsage);
		else
			asked = argv[i];
	}
	if (asked != nullptr && only == count)
		return no_stack_entry(state, "dirs", asked + 1);
	if (asked == nullptr && !lines) {
		print_stack(state, full);
		return {0};
	}
	output_sink out{state.captured_output()};
	for (size_t n = asked != nullptr ? only : 0; n < count; ++n) {
		if (numbered) {
			const tl::decimal digits{n};
			if (digits.view().size() < 2)
				out.put(' ');
			out.put(digits.view());
			out.put("  ");
		}
		put_directory(out, n == 0 ? std::string_view{state.logical_working_directory()}
		                          : state.directory_stack()[n - 1].view(), state, full);
		out.put('\n');
		if (asked != nullptr)
			break;
	}
	return {0};
}

builtin_result bash_pushd(shell_state& state, char** argv) {
	bool stay = false;
	size_t i = 1;
	const size_t count = state.directory_stack().size() + 1;
	size_t at = count;
	bool rotates = false;
	for (; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word == "-n") {
			stay = true;
			continue;
		}
		if (word == "--") {
			++i;
		} else if (word.size() > 1 && (word[0] == '+' || word[0] == '-')) {
			if (!read_stack_index(word, count, at))
				return refuse_stack_word("pushd", argv[i], "invalid number", kPushdUsage);
			rotates = true;
		}
		break;
	}
	auto& stack = state.directory_stack();
	const tl::string here = state.logical_working_directory();
	if (argv[i] != nullptr && argv[i + 1] != nullptr) {
		report("pushd: too many arguments");
		return {1};
	}
	if (rotates && at == count)
		return no_stack_entry(state, "pushd", argv[i]);
	if (argv[i] == nullptr && stack.empty()) {
		report("pushd: no other directory");
		return {1};
	}
	if (rotates || argv[i] == nullptr) {
		tl::vector<tl::string> whole;
		whole.reserve(count);
		whole.push_back(here);
		for (const tl::string& dir : stack)
			whole.push_back(dir);
		if (rotates)
			std::rotate(whole.begin(), whole.begin() + static_cast<ptrdiff_t>(at), whole.end());
		else
			std::swap(whole[0], whole[1]);
		if (!stay)
			if (const builtin_result moved = change_directory(state, whole[0]); moved.status != 0)
				return moved;
		for (size_t k = 1; k < whole.size(); ++k)
			stack[k - 1] = std::move(whole[k]);
		return moved_in_bash(state);
	}
	const tl::string target{argv[i]};
	if (stay) {
		stack.insert(stack.begin(), target);
		return moved_in_bash(state);
	}
	if (const builtin_result moved = change_directory(state, target); moved.status != 0)
		return moved;
	stack.insert(stack.begin(), here);
	return moved_in_bash(state);
}

builtin_result bash_popd(shell_state& state, char** argv) {
	bool stay = false;
	const size_t count = state.directory_stack().size() + 1;
	size_t at = 0;
	const char* asked = nullptr;
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		const std::string_view word{argv[i]};
		if (word == "--")
			break;
		if (word == "-n")
			stay = true;
		else if (word[0] != '+' && word[0] != '-')
			return refuse_stack_word("popd", argv[i], "invalid argument", kPopdUsage);
		else if (!read_stack_index(word, count, at))
			return refuse_stack_word("popd", argv[i], "invalid number", kPopdUsage);
		else
			asked = argv[i];
	}
	auto& stack = state.directory_stack();
	if (stack.empty() || at == count)
		return no_stack_entry(state, "popd", asked);
	if (at == 0) {
		if (!stay)
			if (const builtin_result moved = change_directory(state, tl::string{stack.front()});
			    moved.status != 0)
				return moved;
		at = 1;
	}
	stack.erase(stack.begin() + static_cast<ptrdiff_t>(at - 1));
	return moved_in_bash(state);
}

} // namespace

builtin_result builtin_dirs(shell_state& state, char** argv) {
	if (state.current_emulation().shell == emulation::bash)
		return bash_dirs(state, argv);
	bool full = false, lines = false, numbered = false;
	size_t i = 1;
	for (; is_option_word(state, argv[i]); ++i) {
		if (ends_options(state, argv[i])) {
			++i;
			break;
		}
		for (const char* c = argv[i] + 1; *c != '\0'; ++c) {
			switch (*c) {
				case 'c': state.directory_stack().clear(); return {0};
				case 'l': full = true; break;
				case 'p': lines = true; break;
				case 'v': lines = numbered = true; break;
				default:
					stack_complain(state, "dirs", "bad option: -%c", *c);
					return {1};
			}
		}
	}
	// `dirs dir...` REPLACES the stack below the top with the operands.
	if (argv[i] != nullptr) {
		auto& stack = state.directory_stack();
		stack.clear();
		for (; argv[i] != nullptr; ++i)
			stack.emplace_back(argv[i]);
		return {0};
	}
	if (!lines) {
		print_stack(state, full);
		return {0};
	}
	output_sink out{state.captured_output()};
	const tl::string top = state.logical_working_directory();
	size_t n = 0;
	auto line = [&](std::string_view dir) {
		if (numbered) {
			char digits[24];
			const char* end = std::to_chars(digits, digits + sizeof digits, n).ptr;
			out.put(std::string_view{digits, static_cast<size_t>(end - digits)});
			out.put('\t');
		}
		put_directory(out, dir, state, full);
		out.put('\n');
		++n;
	};
	line(top);
	for (const tl::string& dir : state.directory_stack())
		line(dir);
	return {0};
}

builtin_result builtin_pushd(shell_state& state, char** argv) {
	if (state.current_emulation().shell == emulation::bash)
		return bash_pushd(state, argv);
	size_t i = 1;
	const stack_options o = read_stack_options(argv, i);
	auto& stack = state.directory_stack();
	const tl::string here = state.logical_working_directory();
	if (argv[i] != nullptr && argv[i + 1] != nullptr) {
		stack_complain(state, "pushd", "too many arguments");
		return {1};
	}
	tl::string target;
	long rotate = -1;
	// zsh's pushdtohome: no operand is $HOME.
	std::string_view home;
	const bool to_home = argv[i] == nullptr &&
	                     state.opts().on(zsh_opt::opt::pushdtohome) &&
	                     state.lookup("HOME", home) && !home.empty();
	if (to_home) {
		target.assign(home);
	} else if (argv[i] == nullptr) {
		// No operand: swap the top two.
		if (stack.empty()) {
			stack_complain(state, "pushd", "no other directory");
			return {1};
		}
		target = stack.front();
		stack.erase(stack.begin());
	} else if (bool is_index = false; (rotate = stack_index(state, argv[i], stack.size() + 1, is_index)) >= 0 ||
	                                  is_index) {
		if (rotate < 0) {
			stack_complain(state, "pushd", "%s: no such entry in dir stack", argv[i]);
			return {1};
		}
		if (rotate == 0) {
			drop_pwd_copy(state);
			return {0};
		}
		// `+N`: rotate so entry N is on top; the ones above it go to the bottom.
		tl::vector<tl::string> whole;
		whole.reserve(stack.size() + 1);
		whole.push_back(here);
		for (const tl::string& dir : stack)
			whole.push_back(dir);
		std::rotate(whole.begin(), whole.begin() + rotate, whole.end());
		target = whole.front();
		const builtin_result moved = change_directory(state, target, "pushd", o.letters);
		if (moved.status != 0)
			return moved;
		stack.clear();
		for (size_t k = 1; k < whole.size(); ++k)
			stack.push_back(std::move(whole[k]));
		drop_pwd_copy(state);
		if (stack_announced(state))
			print_stack(state, false);
		return o.quiet ? builtin_result{0} : moved_directory(state);
	} else {
		target = argv[i];
	}
	const builtin_result moved = change_directory(state, target, "pushd", o.letters);
	if (moved.status != 0) {
		if (argv[i] == nullptr && !to_home)
			stack.insert(stack.begin(), target);
		return moved;
	}
	push_directory(state, here);
	drop_pwd_copy(state);
	if (stack_announced(state))
		print_stack(state, false);
	return o.quiet ? builtin_result{0} : moved_directory(state);
}

builtin_result builtin_popd(shell_state& state, char** argv) {
	if (state.current_emulation().shell == emulation::bash)
		return bash_popd(state, argv);
	size_t i = 1;
	const stack_options o = read_stack_options(argv, i);
	auto& stack = state.directory_stack();
	if (stack.empty()) {
		stack_complain(state, "popd", "directory stack empty");
		return {1};
	}
	if (argv[i] != nullptr) {
		bool is_index = false;
		const long at = stack_index(state, argv[i], stack.size() + 1, is_index);
		if (!is_index || at < 0) {
			stack_complain(state, "popd", "%s: no such entry in dir stack", argv[i]);
			return {1};
		}
		if (at > 0) {
			// Removing an entry below the top does not move.
			stack.erase(stack.begin() + (at - 1));
			drop_pwd_copy(state);
			if (stack_announced(state))
				print_stack(state, false);
			return {0};
		}
	}
	const tl::string target = stack.front();
	const builtin_result moved = change_directory(state, target, "popd", o.letters);
	if (moved.status != 0)
		return moved;
	stack.erase(stack.begin());
	drop_pwd_copy(state);
	if (stack_announced(state))
		print_stack(state, false);
	return o.quiet ? builtin_result{0} : moved_directory(state);
}

// bash's `test`: its count rules, and an expression in which a word is an
// operator wherever one may stand - `test -a -a -a` asks for the file `-a`.
struct bash_test {
	char** args;
	size_t count;
	bool newer_than_missing;
	size_t at = 0;
	int depth = 0;
	test_failure fail{};

	[[nodiscard]] std::string_view word(size_t i) const { return i < count ? args[i] : std::string_view{}; }

	bool unary(size_t i) {
		if (!is_test_unary(args[i])) {
			fail = {"unary operator expected", word(i)};
			return false;
		}
		return test_unary(args[i], args[i + 1], fail);
	}

	bool two(size_t i) {
		if (word(i) == "!")
			return !test_one(args[i + 1]);
		return unary(i);
	}

	bool three(size_t i) {
		if (is_test_binary(args[i + 1]))
			return test_binary(args[i], args[i + 1], args[i + 2], newer_than_missing, fail);
		if (word(i + 1) == "-a")
			return test_one(args[i]) && test_one(args[i + 2]);
		if (word(i + 1) == "-o")
			return test_one(args[i]) || test_one(args[i + 2]);
		if (word(i) == "!")
			return !two(i + 1);
		if (word(i) == "(" && word(i + 2) == ")")
			return test_one(args[i + 1]);
		fail = {"binary operator expected", word(i + 1)};
		return false;
	}

	bool either() {
		bool value = both();
		while (fail.message == nullptr && word(at) == "-o") {
			++at;
			const bool right = both();
			value = value || right;
		}
		return value;
	}

	bool both() {
		bool value = term();
		while (fail.message == nullptr && word(at) == "-a") {
			++at;
			const bool right = term();
			value = value && right;
		}
		return value;
	}

	bool term() {
		bool negate = false;
		while (word(at) == "!") {
			++at;
			negate = !negate;
		}
		if (at >= count) {
			fail = {"argument expected", {}};
			return false;
		}
		bool value = false;
		if (word(at) == "(") {
			if (depth >= kMaxTestNesting || stack_room::low()) {
				fail = {"expression nested too deeply", {}};
				return false;
			}
			++at;
			++depth;
			value = either();
			--depth;
			if (fail.message == nullptr && word(at) != ")") {
				if (at < count)
					fail = {"`)' expected, found", args[at], true};
				else
					fail = {"`)' expected", {}};
			}
			++at;
		} else if (at + 3 <= count && is_test_binary(args[at + 1])) {
			value = test_binary(args[at], args[at + 1], args[at + 2], newer_than_missing, fail);
			at += 3;
		} else if (at + 1 < count && is_test_unary(args[at])) {
			value = test_unary(args[at], args[at + 1], fail);
			at += 2;
		} else {
			value = test_one(args[at++]);
		}
		return value != negate;
	}

	bool run() {
		if (count <= 1)
			return count == 1 && test_one(args[0]);
		if (count == 2)
			return two(0);
		if (count == 3)
			return three(0);
		if (count == 4 && word(0) == "!")
			return !three(1);
		if (count == 4 && word(0) == "(" && word(3) == ")")
			return two(1);
		const bool value = either();
		if (fail.message == nullptr && at < count)
			fail = args[at][0] == '-' ? test_failure{"syntax error: unexpected", args[at], true}
			                          : test_failure{"too many arguments", {}};
		return value;
	}
};

builtin_result run_bash_test(std::string_view name, bash_test test) {
	const bool value = test.run();
	const test_failure& fail = test.fail;
	if (fail.message == nullptr) [[likely]]
		return {value ? 0 : 1};
	if (std::string_view{fail.message} == "Illegal number")
		report("%.*s: %.*s: integer expected", static_cast<int>(name.size()), name.data(),
		       static_cast<int>(fail.token.size()), fail.token.data());
	else if (fail.leftover)
		report("%.*s: %s %.*s", static_cast<int>(name.size()), name.data(), fail.message,
		       static_cast<int>(fail.token.size()), fail.token.data());
	else if (fail.token.data() == nullptr)
		report("%.*s: %s", static_cast<int>(name.size()), name.data(), fail.message);
	else
		report("%.*s: %.*s: %s", static_cast<int>(name.size()), name.data(),
		       static_cast<int>(fail.token.size()), fail.token.data(), fail.message);
	return {2};
}

builtin_result builtin_test(shell_state& state, char** argv) {
	const std::string_view name{argv[0]};
	size_t count = argc_of(argv) - 1;
	// `[` is the same utility and must require its closing bracket, which is the
	// only difference between the two spellings. Anything after the `]` is an error
	// too, so the check is on the LAST argument rather than a search.
	if (name == "[") {
		if (count == 0 || std::string_view{argv[count]} != "]") {
			report("[: missing ]");
			return {2};
		}
		--count;
	}
	const emulation shell = state.current_emulation().shell;
	t_test_shell = shell == emulation::sh ? nullptr : &state;
	t_test_zsh = shell != emulation::sh && shell != emulation::bash;
	// zsh's lone `-t` asks about fd 1.
	if (t_test_zsh && count == 1 && std::string_view{argv[1]} == "-t")
		return {isatty(STDOUT_FILENO) == 1 ? 0 : 1};
	if (shell == emulation::bash) [[unlikely]]
		return run_bash_test(
			name, {argv + 1, count, state.opts().on(zsh_opt::opt::newerthanmissing)});
	return run_test(name, argv + 1, count, state.opts().on(zsh_opt::opt::newerthanmissing),
	                state.opts().on(zsh_opt::opt::zshdiagnostics));
}

// --- special builtins --------------------------------------------------------

builtin_result builtin_colon(shell_state&, char**) { return {0}; }

// zsh reads `exit`'s and `return`'s operand as arithmetic: `exit $?+8`. In the
// zsh and lesh presets only, and only once it is not a plain number, so the
// POSIX presets keep their `not a number` at status 2. An expression that fails
// is reported and counts as 0, which is the status zsh then leaves with.
[[nodiscard]] int zsh_status_operand(shell_state& state, const char* operand) {
	arithmetic_result r;
	evaluate_into(operand, state, static_cast<arith_modes>(state.arithmetic_mode() | arith_blank_zero), r);
	if (!r.ok) {
		if (!r.assignment_refused)
			report_zsh({}, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
		return 0;
	}
	return static_cast<int>(r.value);
}

[[nodiscard]] bool zsh_reads_status_as_math(const shell_state& state) {
	const emulation shell = state.current_emulation().shell;
	return shell == emulation::zsh || shell == emulation::lesh;
}

namespace {
// zsh's is the last command's inside a trap as well.
int status_without_operand(const shell_state& state) {
	return state.like_zsh() ? state.last_status()
	                        : state.trap_entry_status().value_or(state.last_status());
}

// The operand of `exit` and `return` without the blanks before it, which
// dash's and bash's strtoimax steps over.
std::string_view status_operand(const shell_state& state, const char* word) {
	const std::string_view text{word};
	return state.like_zsh() ? text : text.substr(std::strspn(word, " \t\n\v\f\r"));
}

// dash takes no negative status.
bool negative_in_sh(const shell_state& state, intmax_t value) {
	return value < 0 && state.current_emulation().shell == emulation::sh;
}
} // namespace

builtin_result builtin_exit(shell_state& state, char** argv) {
	const size_t operand = first_operand(argv);
	// POSIX: with no operand, exit with the status of the last command - except
	// inside a TRAP ACTION, where POSIX XCU `exit` makes "the last command" the one
	// that ran immediately BEFORE the trap action. So `trap '(exit 2); exit' INT`
	// exits with the status of the command the signal interrupted and not with 2,
	// which is exit-p.tst's 'default exit status in signal trap' and dash's answer.
	if (argv[operand] == nullptr)
		return {status_without_operand(state),
		        control_flow::exit_shell};
	if (zsh_refuses_count(state, "exit", argv + operand, 0, 1))
		return kZshRefused;
	if (bash_refuses_count(state, "exit", argv + operand)) [[unlikely]]
		return kBashDiscards;

	// THE WORST OF THE FOUR `std::atoi` SITES, because a script's exit status is
	// what its caller branches on: atoi answered 0 for `notanumber`, so
	// `lesh -c 'exit notanumber'` REPORTED SUCCESS, and truncated `3x` to 3. dash
	// refuses both with `Illegal number` at 2 and so does this now (#63).
	//
	// THE MODULO 256 POSIX APPLIES TO A STATUS IS A SEPARATE RULE AND STAYS ONE.
	// `exit 256` is 0 and `exit 300` is 44 because only the low byte of a status
	// survives waitpid, not because 256 is out of range - it is a perfectly
	// representable int, and it is the KERNEL that truncates it. Conflating the two
	// is how `return 99999999999999999999` came to report -1: a number too large to
	// be an int is refused here, and a number that fits is passed through whole.
	const numeric_result parsed = parse_integer(status_operand(state, argv[operand]),
	                                            numeric_site::exit_status);
	if (parsed.status != numeric_parse::ok || negative_in_sh(state, parsed.value)) {
		if (zsh_reads_status_as_math(state))
			return {zsh_status_operand(state, argv[operand]), control_flow::exit_shell};
		return {report_bad_number(state, "exit", argv[operand], parsed.status)};
	}
	return {static_cast<int>(parsed.value), control_flow::exit_shell};
}

// zsh's `bye`, and `logout`, which only a login shell takes.
builtin_result builtin_leave(shell_state& state, char** argv) {
	if (argv[0][0] == 'l' && !state.login_shell()) {
		report_zsh("logout", "not login shell");
		return {1, control_flow::exit_shell, 1, failure_kind::aborts};
	}
	return builtin_exit(state, argv);
}

// zsh's `ttyctl`: whether a command's changes to the terminal stay. lesh sets
// the terminal up again before every prompt, so frozen is what it always is;
// `-f` and `-u` are for the script that asks.
builtin_result builtin_ttyctl(shell_state& state, char** argv) {
	static bool frozen = false;
	bool asked = true;
	char** at = argv + 1;
	for (; is_option_word(state, *at); ++at) {
		if (ends_options(state, *at)) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			if (*c != 'f' && *c != 'u') {
				report_zsh("ttyctl", "bad option: -%c", *c);
				return {1, control_flow::normal, 1, failure_kind::operational};
			}
			frozen = *c == 'f';
			asked = false;
		}
	}
	if (*at != nullptr) {
		report_zsh("ttyctl", "too many arguments");
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	if (asked) {
		output_sink out{state.captured_output()};
		out.put(frozen ? "tty is frozen\n" : "tty is not frozen\n");
	}
	return {0};
}

// One `export NAME='VALUE'` or `readonly NAME='VALUE'` line, quoted so the shell
// reads it back as exactly these bytes.
//
// POSIX requires the no-operand form of both builtins to print in a form that can
// be RE-INPUT, which is what export-p.tst's `e="$(export -p)"; eval "$e"` round
// trip checks. A name that is MARKED BUT UNSET prints bare - `readonly x`,
// `export x` - and printing `x=''` for it would create the variable on re-input,
// naming something that does not exist. dash prints both forms bare (#71).
// An Array's elements as a list a shell reads back (#283): `('a' 'b c' '')`.
void put_array_list(listing_sink& out, const array_view& elements) {
	out.put('(');
	for (uint32_t i = 0; i < elements.count; ++i) {
		if (i > 0)
			out.put(' ');
		put_single_quoted(out, elements[i]);
		out.flush_if_long();
	}
	out.put(')');
}

void put_declaration(listing_sink& out, std::string_view keyword,
                     const shell_state::variable_row& row) {
	// An Array is not in the environment, so `export -p` has nothing to say of
	// it; `readonly -p` says it in two lines a shell reads back, since a
	// declaration utility takes no list (#283).
	if (row.is_array) {
		if (keyword != "readonly")
			return;
		out.put(row.name);
		out.put('=');
		put_array_list(out, row.elements);
		out.put("\nreadonly ");
		out.put(row.name);
		out.put('\n');
		out.flush_if_long();
		return;
	}
	out.put(keyword);
	out.put(' ');
	out.put(row.name);
	if (row.assigned) {
		out.put('=');
		put_single_quoted(out, row.value);
	}
	out.put('\n');
	out.flush_if_long();
}

// `export` and `readonly` differ in one flag and one predicate, so they share a
// body: writing them twice is how the two would come to disagree about `--`, about
// a bad name, or about what a refused assignment costs.
// The one option `export` and `readonly` have between them (#148). POSIX gives
// both utilities the same `-p` and nothing else, so they share a table for the
// same reason they share a body: two of them would be two chances to disagree.
//
// CLUSTERING COMES WITH THE TABLE, and it is a fix rather than a side effect.
// The loop this replaces compared the WHOLE WORD with `-p`, so `export -pp` was
// `Illegal option -pp` here while dash, bash and zsh all read it as `-p` given
// twice. Harmless today because there is one letter; a live bug the day there
// are two.
struct declaration_opts {
	bool print_only = false;  // -p
};

constexpr auto kDeclaration = args::spec<declaration_opts>(
	args::option{'p', args::field<&declaration_opts::print_only>}
		.help("write the declarations in a form that can be re-input"));

// Whether `export` or `readonly` is asked for what only `typeset` does: an
// array operand, an attribute letter, bash's `+=` (#469). zsh and bash make
// both a typeset, global and with -x or -r. The sh preset asks for none.
bool wants_typeset(shell_state& state, char** argv) {
	const emulation shell = state.current_emulation().shell;
	if (shell == emulation::sh)
		return false;
	// zsh's `export` alone lists `name=value`, as its typeset does.
	// `-p` adds the `export`.
	if (state.like_zsh() &&
	    (argv[1] == nullptr || std::strcmp(argv[1], "-") == 0 ||
	     (std::strcmp(argv[1], "-p") == 0 && argv[2] == nullptr)))
		return true;
	for (const auto& op : state.declaration_operands())
		for (size_t i = 1; argv[i] != nullptr; ++i)
			if (op.text == argv[i])
				return true;
	size_t i = 1;
	for (; argv[i] != nullptr && argv[i][0] == '-' && argv[i][1] != '\0'; ++i) {
		if (std::string_view{argv[i]} == "--") {
			++i;
			break;
		}
		if (std::strspn(argv[i] + 1, "p") != std::strlen(argv[i] + 1))
			return true;
	}
	if (shell == emulation::bash)
		for (; argv[i] != nullptr; ++i) {
			const std::string_view arg{argv[i]};
			if (const size_t eq = arg.find('=');
			    eq != std::string_view::npos && eq != 0 && arg[eq - 1] == '+')
				return true;
		}
	return false;
}

builtin_result run_declaration(shell_state& state, char** argv, bool make_readonly) {
	const std::string_view keyword{argv[0]};
	// zsh's `readonly` is `typeset -r` (owner, 2026-12-18): local in a function,
	// listed as `typeset -r`, and a readonly refusal is the error abort
	// (try_run_builtin), not POSIX's special-builtin exit.
	if (make_readonly && !state.opts().on(zsh_opt::opt::posixbuiltins) &&
	    state.current_emulation().shell != emulation::bash) {
		builtin_result r = builtin_typeset(state, argv);
		if (r.failure != failure_kind::aborts)
			r.failure = failure_kind::operational;
		return r;
	}
	if (wants_typeset(state, argv)) {
		builtin_result r = builtin_typeset(state, argv);
		if (r.failure != failure_kind::aborts)
			r.failure = failure_kind::operational;
		return r;
	}
	// `--` ends the options: readonly-p.tst's 'separator preceding operand' is
	// `readonly -- a=foo`, which without it assigned to a name of `--`. The table
	// answers that once, for every utility, rather than once per loop.
	const auto parsed = args::parse(kDeclaration, argv, state.like_zsh());
	if (parsed.err)
		return {report_option_error(keyword, parsed.err)};
	const bool print_only = parsed.opts.print_only;
	size_t i = static_cast<size_t>(parsed.rest - argv);

	// `-p` PRINTS and ignores any operands, which is dash's behaviour: `readonly -p
	// x` there neither lists x nor makes it readonly.
	if (print_only || argv[i] == nullptr) {
		if (state.current_emulation().shell == emulation::bash) {
			char list[] = "declare", letters[] = "-px";
			if (make_readonly)
				letters[2] = 'r';
			char* listing[] = {list, letters, nullptr};
			return builtin_typeset(state, listing);
		}
		listing_sink out;
		for (const auto& row : state.variables())
			if (make_readonly ? row.readonly : row.exported)
				put_declaration(out, keyword, row);
		return {0};
	}

	for (; argv[i] != nullptr; ++i) {
		const std::string_view arg = state.argument(argv[i]);
		const size_t eq = arg.find('=');
		const std::string_view name = arg.substr(0, eq);
		if (!shell_name::is(name))
			return refuse_name(state, keyword, name);
		state.keep_temporary(name);
		if (eq != std::string_view::npos) {
			if (state.is_array(name) && state.like_zsh()) [[unlikely]] {
				report_zsh(keyword, "%.*s: inconsistent type for assignment",
				           static_cast<int>(name.size()), name.data());
				return {1, control_flow::exit_shell, 1, failure_kind::aborts};
			}
			const bool ok = make_readonly ? state.set(name, arg.substr(eq + 1))
			                              : state.set_exported(name, arg.substr(eq + 1));
			if (!ok) {
				// Both are SPECIAL builtins, so this status exits a non-interactive
				// shell - the dispatch applies that, not this. readonly-p.tst and
				// export-p.tst each have a case that requires exactly it.
				shell_state::report_readonly(keyword, name);
				// zsh: status 1, which try_run_builtin turns into the error abort.
				if (state.opts().on(zsh_opt::opt::errorabort))
					return {1, control_flow::normal, 1, failure_kind::operational};
				return {2};
			}
		} else if (!make_readonly) {
			// `export name` is not an assignment: it is allowed on a readonly
			// variable, and it must not create a value for an unset one. POSIX marks
			// the name "whether or not it is set", the same rule mark_readonly obeys
			// two lines below - which is why both go through a mark_ call and not
			// through set() (#71).
			state.mark_exported(name);
		}
		if (make_readonly)
			state.mark_readonly(name);
	}
	return {0};
}

builtin_result builtin_export(shell_state& state, char** argv) {
	return run_declaration(state, argv, /*make_readonly=*/false);
}

builtin_result builtin_readonly(shell_state& state, char** argv) {
	return run_declaration(state, argv, /*make_readonly=*/true);
}

// WHICH TABLE `unset` REACHES, as ONE field with two letters writing it - which
// is `cd`'s -L/-P shape, and gives last-one-wins for free: `unset -fv x` unsets a
// variable and `unset -vf x` a function, for the same reason `x = 1; x = 2` is 2.
//
// THIS FIELD IS THE WHOLE OF #150. The tree read `unset`'s command line TWICE by
// two different rules: this builtin's own loop, which rejected any option but
// `-v`, and `unset_selects_functions`, which asked `arg.find('f') != npos` - a
// SUBSTRING SEARCH over the whole word, with no notion of which letters `unset`
// actually has. So `unset -qf f` selected the function table by the rule that had
// never heard of `-q`, and the rule that would have rejected `-q` was never
// consulted, because the first one had already returned. Two readings of one
// command line, free to disagree, and they did: dash, bash and zsh all refuse
// `-q` and lesh silently removed the function at status 0.
//
// There is one reading now and it is this table, so the disagreement has nowhere
// to live. That is the same argument the registry `static_assert` (#35) makes one
// layer up.
enum class unset_target : std::uint8_t {
	either,     // no letter: the variable, or in bash a function of the name
	variables,  // -v
	functions,  // -f
	references, // -n: bash's, the nameref itself (#469)
};

struct unset_opts {
	unset_target target = unset_target::either;
	bool by_pattern = false;
};

constexpr auto kUnset = args::spec<unset_opts>(
	args::option{'f', args::field<&unset_opts::target>, unset_target::functions}
		.help("unset functions rather than variables"),
	args::option{'m', args::field<&unset_opts::by_pattern>, true}
		.help("each operand is a pattern; unset every name it matches"),
	args::option{'v', args::field<&unset_opts::target>, unset_target::variables}
		.help("unset variables, which is the default"),
	args::option{'n', args::field<&unset_opts::target>, unset_target::references}
		.help("unset a nameref itself rather than what it names (bash)"));

// `unset -m pattern...` (#347), zsh's: every variable, or with -f every
// function, whose NAME the pattern matches. D07multibyte's %prep runs
// `unset -m LC_\*`. The names are copied out before the first unset, since an
// unset erases the table entry a view would point into; a cold path, so a
// vector of strings is the plain tool. A readonly match is reported and the
// rest still go, then the status is zsh's error abort, as for a named one.
static builtin_result unset_by_pattern(shell_state& state, char** operands, bool functions) {
	tl::vector<tl::string> names;
	if (functions) {
		for (const std::string_view name : state.function_names())
			names.emplace_back(name);
	} else {
		for (const auto& row : state.variables())
			names.emplace_back(row.name);
	}
	int status = 0;
	for (; *operands != nullptr; ++operands) {
		const std::string_view pattern{*operands};
		for (const tl::string& name : names) {
			if (!state.name_matches(pattern, name))
				continue;
			if (functions) {
				state.unset_function(name);
			} else if (!state.unset(name)) {
				shell_state::report_readonly("unset", name);
				status = 2;
			}
		}
	}
	if (status != 0 && state.opts().on(zsh_opt::opt::errorabort))
		return {1, control_flow::normal, 1, failure_kind::operational};
	return {status};
}

static builtin_result builtin_builtin(shell_state& state, char** argv) {
	if (argv[1] == nullptr)
		return {0};
	if (state.current_emulation().shell == emulation::bash) {
		if (argv[1][0] != '-' || argv[1][1] == '\0') {
			report("builtin: %s: not a shell builtin", argv[1]);
			return {1};
		}
		report("builtin: -%c: invalid option", argv[1][1]);
		std::fputs("builtin: usage: builtin [shell-builtin [arg ...]]\n", stderr);
		return {2};
	}
	if (state.opts().on(zsh_opt::opt::zshdiagnostics))
		report_zsh({}, "no such builtin: %s", argv[1]);
	else
		report("builtin: no such builtin: %s", argv[1]);
	return {1};
}

// zsh's `unset 'name[subscript]'`: an Array's element becomes the empty string,
// a range one empty element, a string loses the characters. Nothing there is no
// error; a subscript of 0, or a side that is no number, is.
[[gnu::cold]] static bool zsh_unset_element(shell_state& state, std::string_view name,
                                            std::string_view subscript) {
	std::string_view scalar;
	if (!state.is_array(name) && !state.lookup(name, scalar))
		return true;
	bool failed = false;
	const auto index = [&](std::string_view text) -> int64_t {
		if (failed)
			return 0;
		arithmetic_result r;
		evaluate_into(state.subscript_text(text).view(), state, state.arithmetic_mode(), r);
		if (!r.ok) {
			failed = true;
			report_zsh({}, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
			return 0;
		}
		return zsh_opt::subscript_index(r.value, state.opts().on(zsh_opt::opt::ksharrays));
	};
	const bool whole = subscript == "@" || subscript == "*";
	const size_t comma = subscript.find(',');
	bool range = whole || comma != std::string_view::npos;
	int64_t first = 1;
	int64_t last = -1;
	if (subscript.starts_with('(') || subscript.find(",(") != std::string_view::npos) {
		failed = !state.find_subscript(name, subscript, first, last, range);  // `a[(r)x]`
	} else if (!whole) {
		first = index(subscript.substr(0, comma));
		last = range ? index(subscript.substr(comma + 1)) : first;
	}
	if (failed)
		return false;
	if (range && first == 0 && last != 0)
		first = 1;
	if (first == 0) {
		report_zsh({}, "%.*s: assignment to invalid subscript range", static_cast<int>(name.size()),
		           name.data());
		return false;
	}
	// A range that starts outside the elements names none.
	if (parameter_value now; range && state.lookup_value(name, now) && now.is_array) {
		const auto count = static_cast<int64_t>(now.elements.count);
		if (first > count || first < -count)
			return true;
	}
	const std::string_view blank[] = {std::string_view{}};
	parameter_value now;
	const bool element = first == last && state.lookup_value(name, now) && now.is_array;
	// `a[-1]` of an empty Array makes it one empty element, as in zsh.
	const bool ok = element && first == -1 && now.elements.count == 0 && !now.is_hash()
	                    ? state.set_array(name, blank)
	                : element ? state.clear_element(name, first)
	                          : state.splice(name, first, last, blank);
	if (!ok)
		shell_state::report_readonly("unset", name);
	return ok;
}

// bash's `unset 'name[subscript]'` (#349): the element goes and leaves a gap,
// `[@]` and `[*]` take them all, and a scalar is its own element 0. The status,
// or -1 for a subscript that is no arithmetic.
[[gnu::cold]] static int bash_unset_element(shell_state& state, std::string_view name,
                                            std::string_view subscript) {
	const bool array = state.is_array(name);
	std::string_view scalar;
	if (!array && !state.lookup(name, scalar) && !state.has_entry(name) &&
	    !state.is_local(name))
		return 0;
	bool ok = true;
	if (array && (subscript == "@" || subscript == "*")) {
		ok = state.set_array(name, {});
	} else {
		const arithmetic_result r =
			subscript == "@" || subscript == "*" ? arithmetic_result{.value = 1, .ok = true}
			                                     : evaluate(subscript, state);
		if (!r.ok) {
			report("%.*s: %s", static_cast<int>(subscript.size()), subscript.data(),
			       r.error != nullptr ? r.error : "bad array subscript");
			return -1;
		}
		if (!array && r.value != 0) {
			report("unset: %.*s: not an array variable", static_cast<int>(name.size()), name.data());
			return 1;
		}
		ok = array ? state.remove_element(name, zsh_opt::subscript_index(r.value, true))
		           : state.unset_binding(name);
	}
	if (ok)
		return 0;
	tl::string element{"["};
	element.append(subscript);
	element += ']';
	shell_state::report_readonly("unset", state.is_readonly(name) ? name : element.view());
	return 1;
}

builtin_result builtin_unset(shell_state& state, char** argv) {
	const auto parsed = args::parse(kUnset, argv, state.like_zsh());
	if (parsed.err)
		return {report_option_error("unset", parsed.err)};
	size_t i = static_cast<size_t>(parsed.rest - argv);

	if (zsh_refuses_count(state, "unset", argv + i, 1, SIZE_MAX)) [[unlikely]]
		return kZshRefused;

	if (parsed.opts.by_pattern) [[unlikely]]
		return unset_by_pattern(state, argv + i, parsed.opts.target == unset_target::functions);

	// `unset -f name...` removes FUNCTIONS. It used to live in the executor, because
	// the function table did; #106 moved the table to shell state, and try_run_builtin
	// is handed shell state, so the interception the executor kept for this one form
	// has nothing left to do.
	//
	// POSIX: unsetting a name that is not a function is NOT an error, which is why
	// there is no diagnostic and no status but zero. The operands are deliberately NOT
	// validated as names either - `unset -f 1bad` succeeds silently in dash.
	if (parsed.opts.target == unset_target::functions) {
		int status = 0;
		for (; argv[i] != nullptr; ++i) {
			if (state.like_zsh() && state.lookup_function(argv[i]) == nullptr) {
				report_zsh("unset", "no such hash table element: %s", argv[i]);
				status = 1;
			} else {
				state.unset_function(argv[i]);
			}
		}
		return {status, control_flow::normal, 1, failure_kind::operational};
	}

	if (parsed.opts.target == unset_target::references) [[unlikely]] {
		if (state.current_emulation().shell != emulation::bash)
			return {report_option_error(
				"unset", args::error{args::error_kind::unknown_option, 'n'})};
		int status = 0;
		for (; argv[i] != nullptr; ++i) {
			if (state.is_reference(argv[i]) ? state.unset_reference(argv[i]) : state.unset(argv[i]))
				continue;
			shell_state::report_readonly("unset", argv[i]);
			status = 1;
		}
		return {status};
	}

	int status = 0;
	tl::string resolved;
	for (; argv[i] != nullptr; ++i) {
		// A nameref's target goes, which may be an element.
		if (state.resolve_reference(argv[i], resolved)) [[unlikely]]
			argv[i] = resolved.data();
		// AN OPERAND THAT IS NOT A NAME, refused before anything is unset (#73).
		//
		// `unset 1bad` reported 0 and said nothing - accepted, and silently
		// achieving nothing, which is the stub-that-succeeds shape this project has
		// now paid for seven times. dash reports and exits 2; bash, zsh and yash all
		// diagnose it too.
		//
		// THE RULE WAS ALREADY WRITTEN TWO FUNCTIONS ABOVE. run_declaration refuses
		// exactly this word for `export` and `readonly`, with shell_name::is and this
		// wording, and `unset` is the third utility whose operand POSIX spells NAME.
		// Sharing the predicate is the whole of the fix; a second spelling of "is
		// this a name" is what #63 was opened to end.
		//
		// The `-f` form never reaches here - it returned above - and it is
		// deliberately NOT validated: `unset -f 1bad` succeeds silently in dash, so
		// a check on every operand of every form would have been a fix past the bug.
		// `unset 'f[i]'` on an Array (#283): the element is blanked and the count
		// stays, as in zsh. The subscript is arithmetic; the shell has already
		// expanded the operand, so `unset "f[$i]"` arrives as `f[2]`.
		if (const char* bracket = std::strchr(argv[i], '[');
		    bracket != nullptr && bracket != argv[i]) [[unlikely]] {
			const std::string_view operand{argv[i]};
			const auto open = static_cast<size_t>(bracket - argv[i]);
			const std::string_view name = operand.substr(0, open);
			if (operand.back() == ']' && shell_name::is(name) && state.like_zsh() && !state.is_hash(name)) {
				if (!zsh_unset_element(state, name, operand.substr(open + 1, operand.size() - open - 2)))
					status = 1;
				continue;
			}
			// A hash's subscript is its key, as written (#365): `unset 'h[a b]'`.
			if (operand.back() == ']' && shell_name::is(name) && state.is_hash(name)) [[unlikely]] {
				const std::string_view key = operand.substr(open + 1, operand.size() - open - 2);
				// bash expands it once more: `unset 'h["$k"]'`.
				if (state.current_emulation().shell == emulation::bash
				        ? !state.unset_key(name, state.subscript_text(key).view())
				        : !state.unset_key(name, key)) {
					shell_state::report_readonly("unset", name);
					status = 2;
				}
				continue;
			}
			if (operand.back() == ']' && shell_name::is(name) &&
			    state.opts().on(zsh_opt::opt::basharrays)) {
				const tl::string sub =
					state.subscript_text(operand.substr(open + 1, operand.size() - open - 2));
				// `a[$i]` with no `i` is a[0], as in an expansion.
				const bool blank = sub.view().empty() && operand.size() - open > 2;
				const int one = bash_unset_element(state, name, blank ? "0" : sub.view());
				if (one < 0)  // no number: the rest of the line goes, as bash has it
					return {1, control_flow::exit_shell, 1, failure_kind::aborts};
				status = std::max(status, one);
				continue;
			}
			if (operand.back() == ']' && shell_name::is(name) && state.is_array(name)) {
				const arithmetic_result r =
					evaluate(operand.substr(open + 1, operand.size() - open - 2), state);
				if (!r.ok) {
					report("unset: %s: %s", argv[i], r.error != nullptr ? r.error : "bad subscript");
					return {2};
				}
				if (!state.clear_element(name, zsh_opt::subscript_index(
				                                   r.value, state.opts().on(zsh_opt::opt::ksharrays)))) {
					shell_state::report_readonly("unset", name);
					status = 2;
				}
				continue;
			}
		}
		if (!shell_name::is(argv[i]))
			return refuse_name(state, "unset", argv[i]);
		// POSIX: unsetting a readonly variable is an error, and `unset` is a special
		// builtin, so it takes a non-interactive shell down with it. Two cases in
		// unset-p.tst check that, and both were passing silently.
		if (parsed.opts.target == unset_target::either &&
		    state.current_emulation().shell == emulation::bash && !state.has_entry(argv[i]) &&
		    state.has_function(argv[i])) [[unlikely]] {
			state.unset_function(argv[i]);
			continue;
		}
		if (state.current_emulation().shell == emulation::bash ? !state.unset_binding(argv[i])
		                                                       : !state.unset(argv[i])) {
			shell_state::report_readonly("unset", argv[i]);
			status = 2;
		}
	}
	// zsh: status 1, which try_run_builtin turns into the error abort. In
	// bash's posix mode it ends a script, as POSIX has it.
	if (status != 0 && state.opts().on(zsh_opt::opt::errorabort)) {
		if ((state.opts().shopts & shopt::kPosix) != 0)
			return {1};
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	return {status};
}

// `set -o` with no name: the current settings, one per line.
//
// POSIX leaves the format unspecified. dash's is the reference for the floor, so
// the header line and the 16-column name field are copied from it exactly:
//
//     Current option settings
//     errexit         off
//
// Which options APPEAR is where lesh diverges: dash lists four of its own
// (`interactive`, `stdin`, `emacs`, `debug`) that POSIX does not name and lesh
// does not have, and omits nothing lesh has. Listing lesh's own set is the only
// honest answer - printing a name for a switch that does not exist would be the
// lie `set -o` is supposed to expose. Recorded per ADR-0001.
void print_options_verbose(const shell_state::options& o) {
	std::fputs("Current option settings\n", stdout);
	for (const auto& row : shell_state::option_table()) {
		if (row.name.empty())
			continue;  // `-h` has a letter and no POSIX `-o` spelling
		std::printf("%-16.*s%s\n", static_cast<int>(row.name.size()), row.name.data(),
		            o.*row.field ? "on" : "off");
	}
}

// `set +o`: the same settings as commands that RE-INPUT them, which is what POSIX
// requires of this form and the only property set-p.tst's round-trip depends on.
void print_options_reinputtable(const shell_state::options& o) {
	for (const auto& row : shell_state::option_table()) {
		if (row.name.empty())
			continue;
		std::printf("set %co %.*s\n", o.*row.field ? '-' : '+',
		            static_cast<int>(row.name.size()), row.name.data());
	}
}

// `set`'s table, and the hardest one in the tree (#148).
//
// THE ROWS BIND THE OPTION STATE ITSELF. Every POSIX shell option is already a
// `bool` field of `shell_state::options`, which is exactly what a `toggle` row
// binds - so `set -x` and `set +x` are one row writing one field, and the deviant
// the research note kept setting aside (`+x` is not an option word anywhere else)
// becomes the most ordinary thing in the table.
//
// A scan struct DERIVES from the option state rather than copying it field by
// field: `-o NAME` needs somewhere to put the name, a spec requires every row to
// bind one struct, and eleven hand-written copies in and eleven out would be
// eleven chances to forget the twelfth. Seeding is then one assignment and
// writing back is one assignment.
//
// `set -h` HAS NO `-o` SPELLING and `pipefail`, `vi`, `nolog` and `ignoreeof`
// have no letter; shell_state::option_table() is where that asymmetry lives, and
// `apply_option_name` is still what reads it. The letters are the rows.
struct set_scan : shell_state::options {
	// `-o NAME` / `+o NAME`. A default-constructed view has a NULL data pointer and
	// `set -o ''` gives an empty one that is not null, so the two stay apart - and
	// `set -o ''` keeps reaching `apply_option_name`, which refuses it.
	std::string_view name{};
};

// `shell_option<&shell_state::options::trace>` - one row's binding.
//
// `&shell_state::options::trace` has type `bool options::*` however it is spelled,
// including through the derived struct ([expr.unary.op]/4), and a spec requires
// every row to bind ONE struct. The base-to-derived conversion is the language's
// own way of saying "the same field, seen from here", and it is a constant
// expression, so the row is still built at compile time.
template <bool shell_state::options::*Member>
inline constexpr auto shell_option = args::field<static_cast<bool set_scan::*>(Member)>;

constexpr auto kSet = args::spec<set_scan>(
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
	args::option{'o', args::field<&set_scan::name>, args::value("NAME")}
		.plus_sigil()
		.help("set the option NAME names; with no NAME, list the options"));

// bash's `caller [n]` (#469): where the running function or dot script was
// called, `LINE FILE`, or of the nth call out `LINE NAME FILE`. Status 1 where
// there is no such call.
// bash's `suspend` (#469): the shell and its process group stop, until the
// shell that started it says SIGCONT.
builtin_result builtin_suspend(shell_state& state, char** argv) {
	char** at = argv + 1;
	bool force = false;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		if (const size_t f = std::strspn(*at + 1, "f"); (*at)[1 + f] != '\0') {
			report("suspend: -%c: invalid option", (*at)[1 + f]);
			return {2};
		}
		force = true;
	}
	if (*at != nullptr) {
		report("suspend: too many arguments");
		return {2};
	}
	if (!force && !state.forms_process_groups()) {
		report("suspend: cannot suspend: no job control");
		return {1};
	}
	if (!force && state.login_shell()) {
		report("suspend: cannot suspend a login shell");
		return {1};
	}
	std::fflush(nullptr);
	(void)::kill(0, SIGSTOP);
	return {0};
}

builtin_result builtin_caller(shell_state& state, char** argv) {
	char** at = argv + 1;
	if (*at != nullptr && std::strcmp(*at, "--") == 0)
		++at;
	size_t n = 0;
	const bool given = *at != nullptr;
	if (given) {
		const std::string_view word{*at};
		const lesh::digit_run digits = lesh::scan_digits(word, 10, INT32_MAX);
		if (word.empty() || digits.consumed != word.size()) {
			report("caller: %s: %s", *at, word[0] == '-' ? "invalid option" : "invalid number");
			return {2};
		}
		n = static_cast<size_t>(digits.value);
	}
	using list = shell_state::call_list;
	const array_view lines = state.call_stack(list::line);
	const array_view files = state.call_stack(list::source);
	const array_view names = state.call_stack(list::function);
	if (given ? n + 1 >= names.count : lines.count == 0)
		return {1};
	output_sink out{state.captured_output()};
	out.put(lines[static_cast<uint32_t>(n)]);
	out.put(' ');
	if (given) {
		out.put(names[static_cast<uint32_t>(n + 1)]);
		out.put(' ');
	}
	out.put(n + 1 < files.count ? files[static_cast<uint32_t>(n + 1)] : std::string_view{"NULL"});
	out.put('\n');
	return {0};
}

// Bare `set`: every assigned variable, sorted, one `NAME=VALUE` a line in a form
// the shell reads back (#273 B-13). The quoting is bash's and zsh's - bare when
// no byte needs it, single quotes otherwise - where dash quotes every value.
void print_variables(const shell_state& state) {
	const auto plain = [](unsigned char c) {
		return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		       c == '_' || c == '/' || c == '.' || c == ',' ||
		       c == ':' || c == '@' || c == '%' || c == '+' || c == '-' || c == '=';
	};
	listing_sink out;
	for (const auto& row : state.variables()) {
		if (!row.assigned)
			continue;
		out.flush_if_long();
		out.put(row.name);
		if ((state.display_flags(row.name) & shell_state::hide_value) != 0) [[unlikely]] {
			out.put('\n');
			continue;
		}
		out.put('=');
		if (row.is_array) {
			put_array_list(out, row.elements);  // #283
			out.put('\n');
			continue;
		}
		// dash quotes every value.
		bool bare = !row.value.empty() && state.current_emulation().shell != emulation::sh;
		for (size_t i = 0; bare && i < row.value.size(); ++i)
			bare = plain(static_cast<unsigned char>(row.value[i]));
		if (bare)
			out.put(row.value);
		else
			put_single_quoted(out, row.value);
		out.put('\n');
	}
}

// `set -A name value...` and `set +A name value...` (#368). Cold: a copy of
// the old elements is the plain way to keep the ones `+A` does not replace.
builtin_result set_array_operand(shell_state& state, char** argv) {
	const std::string_view name{argv[2]};
	if (!shell_name::is(name)) {
		report("set: %s: not an identifier", argv[2]);
		return {1};
	}
	tl::vector<tl::string> kept;
	if (argv[1][0] == '+') {
		if (!state.close_gaps(name)) {
			shell_state::report_readonly("set", name);
			return {1};
		}
		parameter_value old;
		if (state.lookup_value(name, old) && old.is_array)
			for (uint32_t i = 0; i < old.elements.count; ++i)
				kept.emplace_back(old.elements[i]);
	}
	tl::vector<std::string_view> values;
	size_t given = 0;
	char** v = argv + 3;
	// ksh's reading: options go on after the name, and `--` or `-` ends them.
	if (*v != nullptr && state.opts().on(zsh_opt::opt::ksharrays))
		if (const std::string_view word{*v}; word == "--" || word == "-" || word == "+")
			++v;
	for (; *v != nullptr; ++v, ++given)
		values.emplace_back(*v);
	for (size_t i = given; i < kept.size(); ++i)
		values.emplace_back(kept[i]);
	if (!state.set_array(name, {values.data(), values.size()})) {
		shell_state::report_readonly("set", name);
		return {1};
	}
	return {0};
}

builtin_result builtin_set(shell_state& state, char** argv);

// zsh's `s` and `A` in the option words of `set`, `cur` before the first word that
// has one: `s` sorts the operands, downwards after a `+`, and `-A name`, or
// `-Aname`, gives them to an Array. The other letters are set's own.
[[gnu::cold]] builtin_result set_sorted(shell_state& state, char** argv, char** cur) {
	tl::vector<tl::string> words;
	char** at = cur + 1;
	char order = 0;
	char array = 0;
	const char* name = nullptr;
	bool separator = false;
	for (; *at != nullptr && ((*at)[0] == '-' || (*at)[0] == '+') && name == nullptr; ++at) {
		const std::string_view word{*at};
		if (word.size() == 1 || word == "--") {
			separator = true;
			++at;
			break;
		}
		tl::string rest;
		rest.push_back(word[0]);
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			if (*c == 's') {
				order = word[0];
			} else if (*c == 'A') {
				array = word[0];
				name = c[1] != '\0' ? c + 1 : at[1] != nullptr ? *++at : "";
				break;
			} else if (*c == 'o') {
				rest.append(c);
				if (c[1] == '\0' && at[1] != nullptr) {
					words.push_back(std::move(rest));
					rest.assign(*++at);
				}
				break;
			} else {
				rest.push_back(*c);
			}
		}
		if (rest.size() > 1)
			words.push_back(std::move(rest));
	}
	if (!words.empty()) {
		tl::vector<char*> options;
		options.push_back(argv[0]);
		for (const tl::string& word : words)
			options.push_back(const_cast<char*>(word.c_str()));
		options.push_back(nullptr);
		if (const builtin_result result = builtin_set(state, options.data());
		    result.status != 0 || result.flow != control_flow::normal)
			return result;
	}
	tl::vector<char*> operands;
	for (; *at != nullptr; ++at)
		operands.push_back(*at);
	if (order != 0) {
		const ::locale_t locale = collate::named(collate::sorting_name(
			[&](std::string_view key, std::string_view& value) { return state.lookup(key, value); }));
		std::sort(operands.begin(), operands.end(), [&](const char* x, const char* y) {
			if (order == '+')
				std::swap(x, y);
			const std::string_view a = state.argument(x);
			const std::string_view b = state.argument(y);
			const int c = locale != nullptr ? collate_values(a, b, locale) : 0;
			return c != 0 ? c < 0 : a < b;
		});
	}
	const bool given = !operands.empty() || separator;
	operands.push_back(nullptr);
	if (name == nullptr) {
		if (given)
			state.set_positional(operands.data());
		return {0};
	}
	char sign[] = {array, 'A', '\0'};
	tl::vector<char*> whole;
	whole.push_back(argv[0]);
	whole.push_back(sign);
	whole.push_back(const_cast<char*>(name));
	for (char* const operand : operands)
		whole.push_back(operand);
	return set_array_operand(state, whole.data());
}

// Whether an option word holds one of the letters only bash has (#469), which
// kSet does not name: `set -E`, `set -Eeuo pipefail`.
bool has_bash_letter(const char* word) {
	return word != nullptr && (word[0] == '-' || word[0] == '+') &&
	       word[1] != '-' && std::strpbrk(word + 1, "BEHPTkpt") != nullptr;
}

// Such a word, in the bash preset: the words it took, or 0 with the error
// reported.
[[gnu::cold]] size_t apply_bash_word(shell_state& state, char** word) {
	size_t taken = 1;
	const bool on = (*word)[0] == '-';
	for (const char* letter = *word + 1; *letter != '\0'; ++letter) {
		std::string_view name = bash_option_name(*letter);
		if (*letter == 'o') {
			if (word[taken] == nullptr) {
				output_sink out{state.captured_output()};
				list_bash_options(state, out, !on);
				continue;
			}
			name = word[taken++];
		}
		switch (name.empty() ? option_change::unknown : set_bash_option(state, name, on)) {
			case option_change::applied: break;
			case option_change::refused:
				report("set: %.*s: not supported", static_cast<int>(name.size()), name.data());
				return 0;
			case option_change::unknown:
				if (*letter == 'o')
					report("set: %.*s: invalid option name", static_cast<int>(name.size()), name.data());
				else
					report("set: -%c: invalid option", *letter);
				return 0;
		}
	}
	return taken;
}

namespace {

// Whether the words of a `set` turn `-m` on by name or letter.
bool names_monitor(char** word) noexcept {
	for (; *word != nullptr && **word == '-'; ++word) {
		const std::string_view one{*word};
		if (one == "-o") {
			if (word[1] != nullptr && std::string_view{word[1]} == "monitor")
				return true;
			if (word[1] != nullptr)
				++word;
		} else if (one.find('m') != std::string_view::npos) {
			return true;
		}
	}
	return false;
}

} // namespace

// zsh's names for `set -o` that lesh's own table has for something else:
// `monitor` states a fact there, and `log` is an alias of nohistnofunctions
// where `nolog` is POSIX's inert option (#319).
[[gnu::cold]] static bool means_another_option(std::string_view name) {
	return name == "monitor" || name == "nomonitor" || name == "log" || name == "nolog";
}

[[gnu::cold]] static builtin_result refuse_change(std::string_view word) {
	report_zsh("set", "can't change option: %.*s", static_cast<int>(word.size()), word.data());
	return {1, control_flow::exit_shell, 1, failure_kind::aborts};
}

builtin_result builtin_set(shell_state& state, char** argv) {
	if (argv[1] == nullptr) {
		if (state.current_emulation().shell == emulation::bash) {
			listing_sink out{state.captured_output()};
			list_bash_variables(state, out);
			return {0};
		}
		if (!state.like_zsh()) {
			print_variables(state);
			return {0};
		}
		return builtin_typeset(state, argv);  // zsh's listing, `name=value`
	}
	// zsh's `set -A name [value...]` and `set +A name [value...]` (#368):
	// assign an Array, or with `+` overwrite only its first elements.
	// add-zsh-hook writes its hook Arrays this way.
	if ((argv[1][0] == '-' || argv[1][0] == '+') && argv[1][1] == 'A' && argv[1][2] == '\0' &&
	    argv[2] != nullptr) [[unlikely]]
		return set_array_operand(state, argv);

	// `-m` and `+m` take effect once the words are read (#275). In the zsh and
	// lesh presets a script has no job control to turn on (ADR-0015).
	// At a prompt of theirs it is on, and stays so whatever is said.
	const struct monitor_change : unwind_canary::guard {
		shell_state& state;
		char** argv;
		const bool was;
		~monitor_change() {
			const bool now = state.opts().monitor;
			if (state.like_zsh() && state.interactive() &&
			    (now != was || (!state.opts().job_notices && names_monitor(argv + 1)))) [[unlikely]]
				state.mutable_opts().job_notices = now;
			if (now == was && (!now || state.forms_process_groups())) [[likely]]
				return;
			if (state.like_zsh()) {
				if (state.interactive())
					state.mutable_opts().monitor = state.forms_process_groups();
			} else if (now != was || names_monitor(argv + 1)) {
				// A subshell says on and has none (join_job): `(set -m; ...)`.
				state.set_job_control(now);
			}
		}
	} monitor{{}, state, argv, state.opts().monitor};

	// The scan IS the option state, seeded from it. A word that is refused half way
	// therefore leaves the letters it had already applied applied - `set -x -Z`
	// turns on xtrace and then reports - which is what the loop this replaces did,
	// and what dash does.
	set_scan scan;
	static_cast<shell_state::options&>(scan) = state.opts();

	// ONE OPTION WORD AT A TIME, because `-o NAME` is applied AS IT ARRIVES. A
	// string_view field holds one name and `set -o allexport -o noglob` gives it
	// two - dash applies both, and so does this. The sigil is per occurrence for
	// the same reason: `set -o errexit +o xtrace` turns one on and the other off,
	// and a stored view cannot remember which sigil it arrived under.
	char** cur = argv;
	bool separator = false;
	for (;;) {
		scan.name = {};
		// A lone `+` is no option and no operand. sh and bash read on after it,
		// zsh takes what follows as the operands and lists the names for none.
		if (cur[1] != nullptr && cur[1][0] == '+' && cur[1][1] == '\0') [[unlikely]] {
			++cur;
			if (!state.like_zsh())
				continue;
			// For none the positional parameters are emptied too, and after another
			// option, `set -e +`, that is all.
			builtin_result listed{0};
			if (cur[1] == nullptr && cur == argv + 1)
				listed = builtin_typeset(state, argv);
			state.set_positional(cur + 1);
			return listed;
		}
		if (has_bash_letter(cur[1]) && state.current_emulation().shell == emulation::bash) [[unlikely]] {
			const size_t taken = apply_bash_word(state, cur + 1);
			if (taken == 0)
				return {2};
			static_cast<shell_state::options&>(scan) = state.opts();
			cur += taken;
			continue;
		}
		if ((state.like_zsh() || state.current_emulation().shell == emulation::ksh) &&
		    zsh_opt::has_zsh_letter(cur[1], "oAs")) [[unlikely]]
			return set_sorted(state, argv, cur);
		if (state.like_zsh() && zsh_opt::has_zsh_letter(cur[1])) [[unlikely]] {
			const size_t taken = apply_letter_word(state, "set", cur + 1, cur[1][0] == '-');
			if (taken == 0)
				return {1, control_flow::normal, 1, failure_kind::operational};
			static_cast<shell_state::options&>(scan) = state.opts();
			cur += taken;
			continue;
		}
		const option_word step = next_option_word(kSet, cur, scan);
		state.mutable_opts() = scan;
		if (step.err) {
			if (step.err.kind == args::error_kind::missing_argument &&
			    step.err.letter == 'o') {
				// A BARE `set -o` LISTS. `next_option_word` widens its window only
				// when argv really does hold a next word, so a missing argument to
				// `-o` can only mean there is none - which is exactly the condition
				// the loop tested as `argv[i + 1] == nullptr`. dash prints the verbose
				// form for `-o` and the re-inputtable form for `+o`, and set-p.tst's
				// round trip depends on the second.
				if (state.current_emulation().shell == emulation::bash) {
					output_sink out{state.captured_output()};
					list_bash_options(state, out, cur[1][0] != '-');
				} else if (state.like_zsh())
					list_every_option(state, cur[1][0] != '-');
				else if (cur[1][0] == '-')
					print_options_verbose(state.opts());
				else
					print_options_reinputtable(state.opts());
				cur += 1;
				break;
			}
			// zsh's `-i` and `-t`, which no shell can change.
			if (state.like_zsh() && (step.err.letter == 'i' || step.err.letter == 't'))
				return refuse_change(step.err.letter == 'i' ? "-i" : "-t");
			return {report_option_error("set", step.err)};
		}
		// `-m` in a zsh-like script: there is no job control to turn on.
		if (scan.monitor && !monitor.was && state.like_zsh() && !state.interactive())
			[[unlikely]] {
			state.mutable_opts().monitor = false;
			return refuse_change("-m");
		}
		if (scan.name.data() != nullptr) {
			// One option table, shared with command-line parsing
			// (runtime/invocation.h), so `set -o monitor` and `sh -o monitor` cannot
			// disagree about which names exist.
			//
			// An unknown name is an ERROR, not something to shrug at. The return
			// value was once discarded with a `(void)`, so `set -o bogus` succeeded
			// silently - and `set` is a special builtin, so dash both reports and
			// exits a non-interactive shell. Status 2 and the wording are dash's.
			//
			// `zsh` IS NOT AN OPTION BUT A PRESET (#329, owner 2026-12-19): `set
			// -o zsh` is `emulate zsh` and `set +o zsh` is `emulate sh`, kept so
			// the spelling #283 taught still works. `set -o` does not list it.
			if (scan.name == "zsh") {
				state.install_emulation({cur[1][0] == '-' ? emulation::zsh : emulation::sh, false});
				static_cast<shell_state::options&>(scan) = state.opts();
			} else if (state.like_zsh() && means_another_option(scan.name)) {
				if (change_option_word(state, scan.name, cur[1][0] == '-') != option_change::applied)
					return refuse_change(scan.name);
				static_cast<shell_state::options&>(scan) = state.opts();
			} else if (shell_state::apply_option_name(scan, scan.name, cur[1][0] == '-')) {
			} else if (state.current_emulation().shell == emulation::bash &&
			           set_bash_option(state, scan.name, cur[1][0] == '-') ==
			               option_change::applied) {
				static_cast<shell_state::options&>(scan) = state.opts();
			} else {
				// zsh's `set -o` takes every name `setopt` does - `set -o
				// glob`, `set -o globdots` - where sh and bash know only theirs.
				const emulation shell = state.current_emulation().shell;
				const option_change made =
					shell == emulation::sh || shell == emulation::bash
						? option_change::unknown
						: change_option_word(state, scan.name, cur[1][0] == '-');
				if (made == option_change::refused && state.like_zsh())
					return refuse_change(scan.name);
				if (made == option_change::applied) {
					static_cast<shell_state::options&>(scan) = state.opts();
				} else if (state.like_zsh()) {
					report_zsh("set", "no such option: %.*s", static_cast<int>(scan.name.size()),
					           scan.name.data());
					return {1, control_flow::exit_shell, 1, failure_kind::aborts};
				} else {
					report("set: Illegal option %co %.*s", cur[1][0],
					       static_cast<int>(scan.name.size()), scan.name.data());
					return {2};
				}
			}
			// #416: `set -o sound` where there is no audio device leaves it off,
			// with one line, and is not an error: `set` is a special builtin,
			// and a script must not end because the machine has no speakers.
			if (scan.sound && state.sound_refused(true)) {
				report("set: sound: no audio device");
				scan.sound = false;
			}
			state.mutable_opts() = scan;
		}
		cur += step.consumed;
		if (step.done) {
			separator = step.separator;
			break;
		}
	}

	// Only replace the positional parameters when operands were actually given -
	// bare `set -e` must not clear them, which is why this is conditional rather
	// than unconditional. A bare `set --` DOES clear them, which is why the
	// separator is a fact the driver hands back rather than one re-read from argv.
	size_t i = static_cast<size_t>(cur + 1 - argv);
	// A lone `-` is not an operand: bash and dash end the options there and turn
	// -x and -v off, POSIX's obsolescent spelling of `set +xv --` (#273 B-13).
	// Alone it keeps the positional parameters, as `set --` does not.
	// zsh ends the options, leaves the two on and takes what follows, nothing
	// included, as the operands.
	if (!separator && argv[i] != nullptr && argv[i][0] == '-' && argv[i][1] == '\0') {
		if (!state.like_zsh()) {
			state.mutable_opts().trace = false;
			state.mutable_opts().verbose = false;
		}
		separator = state.like_zsh();
		++i;
	}
	if (argv[i] != nullptr || separator)
		state.set_positional(argv + i);  // straight into the frame (#350 stage 3)
	return {0};
}

// Writes `text` so the shell reads it back as exactly these bytes: wrapped in
// single quotes, with each embedded single quote spelled `'\''`.
//
// POSIX requires `trap` with no operands to print the traps in a form that can be
// RE-INPUT, and a trap command containing a quote is the case that decides whether
// it really can be. Printing the text raw produced a line that changed meaning
// when it was sourced back.
void put_single_quoted(output_sink& out, std::string_view text) {
	out.put('\'');
	for (size_t at = 0; (at = text.find('\'')) != std::string_view::npos; text.remove_prefix(at + 1)) {
		out.put(text.substr(0, at));
		out.put(zsh_opt::rc_quotes() ? "''" : "'\\''");
	}
	out.put(text);
	out.put('\'');
}

// One `trap -- ACTION CONDITION` line.
//
// `include_default` is what `-p` adds. Without it a condition at its default
// disposition prints nothing, because there is nothing to restore; with it the
// line reads `trap -- - NAME`, which is how a caller saves and restores a trap it
// has not set.
void print_trap(const shell_state& state, int signo, bool include_default) {
	const signal_state& sigs = state.signals();
	const std::string_view name = sigs.trap_condition_name(signo);
	if (name.empty())
		return;
	// zsh's TRAPxxx: the trap is the function, and zsh lists it as `functions`
	// would.
	if (sigs.is_function_trap(signo)) {
		if (signo == kExitTrap && state.like_zsh() && !state.substitution_runs_exit_function())
			return;
		tl::string text;
		write_function_text(text, state, state.trap_function_name(signo).view());
		std::fwrite(text.data(), 1, text.size(), stdout);
		return;
	}
	// zsh quotes the action only when it must (quotedzputs): `trap -- int INT`.
	const emulation shell = state.current_emulation().shell;
	const bool zsh_quoting = shell == emulation::zsh || shell == emulation::lesh;
	const auto put_action = [&](std::string_view action) {
		output_sink out;
		if (zsh_quoting)
			put_zsh_quoted(out, action);
		else
			put_single_quoted(out, action);
	};
	// bash lists a signal with its SIG.
	const bool prefix = signo != kExitTrap && signo < kMaxSignal &&
	                    state.current_emulation().shell == emulation::bash;
	const auto put_name = [&] {
		std::printf(" %s%.*s\n", prefix ? "SIG" : "", static_cast<int>(name.size()), name.data());
	};
	// A signal ignored on entry, in a preset where that stands (#495). bash lists
	// every one of them as ignored, whether or not a trap was asked for; dash lists
	// what was asked for, though it has no effect. -p has nothing to add: the
	// condition cannot be changed, so there is nothing to restore.
	if (sigs.cannot_be_trapped(signo)) {
		const std::string_view asked = prefix ? std::string_view{} : sigs.trap_command(signo);
		if (!prefix && asked.empty() && !sigs.refused_ignore(signo))
			return;
		std::fputs("trap -- ", stdout);
		put_action(asked);
		put_name();
		return;
	}
	switch (sigs.disposition_of(signo)) {
		case disposition::ignore:
			std::fputs("trap -- ", stdout);
			put_action("");
			break;
		case disposition::handler:
			std::fputs("trap -- ", stdout);
			put_action(sigs.trap_command(signo));
			break;
		case disposition::default_action: {
			// A command may still be recorded here: a subshell reverts the ACTION to
			// default but keeps the text, so `trap` reports what it inherited. That
			// is what makes `saved=$(trap)` able to save a parent's traps.
			// In zsh only a stage of a pipeline lists it.
			const std::string_view inherited = sigs.trap_command(signo);
			if (!inherited.empty() && !(zsh_quoting && sigs.hidden_from_zsh(signo))) {
				std::fputs("trap -- ", stdout);
				put_action(inherited);
				break;
			}
			if (!include_default)
				return;
			std::fputs("trap -- -", stdout);
			break;
		}
	}
	put_name();
}

// True for an unsigned decimal integer. POSIX: when `trap`'s first operand is one,
// EVERY operand is a condition and each is reset to its default - so `trap 2 QUIT`
// resets both rather than running the command `2` on QUIT.
bool is_unsigned_integer(std::string_view text) {
	if (text.empty())
		return false;
	for (const char c : text)
		if (c < '0' || c > '9')
			return false;
	return true;
}

// EVERY non-zero status `trap` reports comes from one place: a condition operand
// that names no signal on this platform. ISSUE #66 is that the shell then treated
// it as a reason to exit.
//
// POSIX XCU 2.8.1 makes a special builtin's failure fatal to a non-interactive
// shell for a UTILITY SYNTAX ERROR, which that table spells out as "option or
// operand error" - a command line that is not the shape the utility accepts. This
// is not one. `INT`, `URG` and `9` are all well-formed conditions; whether this
// platform HAS them is a runtime lookup, the same class of question as `cd` on a
// directory that is not there, and `trap` reports it the way any utility reports
// an operation it could not perform.
//
// The platform is the argument that settles it. SIGURG, SIGINFO and SIGPWR are not
// present everywhere, so a shell that made an unknown name fatal would have made
// 2.8.1's own rule depend on which kernel the script was running under - and it
// ended `trap "" "" || echo reached` at a line whose author had written down that
// the failure was expected. dash, bash, zsh and yash all report and carry on.
//
// Returned on the success path too, where the field is not read: the alternative
// is for each `return` to decide, and the point of putting the answer in one
// function is that `trap` has only one answer to give.
[[nodiscard]] constexpr builtin_result trap_condition_status(int status) noexcept {
	return {status, control_flow::normal, 1, failure_kind::operational};
}

// The condition a word names in this preset, or -1. The sh preset is dash's,
// which has no DEBUG trap (#428). bash has RETURN and not ZERR, and both read a
// name in either case.
[[nodiscard]] int condition_named(const shell_state& state, const char* word) {
	const emulation shell = state.current_emulation().shell;
	if (shell != emulation::bash && shell != emulation::sh)
		return signal_state::trap_condition_number(word);
	tl::string name;
	for (const char* c = word; *c != '\0'; ++c)
		name.push_back(*c >= 'a' && *c <= 'z' ? static_cast<char>(*c - 'a' + 'A') : *c);
	if (shell == emulation::sh) {
		const int signo = signal_state::trap_condition_number(name.view());
		return signo == kDebugTrap ? -1 : signo;
	}
	if (name.view() == "RETURN")
		return kReturnTrap;
	return name.view() == "ZERR" ? -1 : signal_state::trap_condition_number(name.view());
}

constexpr int kUsage = 2;

// bash's `trap -l`: five to a line.
void list_signals() {
	int column = 0;
	for (int i = 1; i < kMaxSignal; ++i) {
		const std::string_view name = signal_state::signal_name(i);
		if (name.empty())
			continue;
		++column;
		std::printf("%2d) SIG%.*s%c", i, static_cast<int>(name.size()), name.data(),
		            column % 5 == 0 ? '\n' : '\t');
	}
	if (column % 5 != 0)
		std::fputc('\n', stdout);
}

[[gnu::cold]] builtin_result trap_usage() {
	std::fputs("trap: usage: trap [-Plp] [[action] signal_spec ...]\n", stderr);
	return {kUsage, control_flow::normal, 1, failure_kind::operational};
}

// What bash's `trap` asks before it sets anything: -l, -p, -P and no operand.
// -p prints only a trap there is, and -P its action alone.
[[gnu::cold]] builtin_result print_bash_traps(const shell_state& state, char** operands, bool list,
                                              bool print, bool actions) {
	constexpr auto answer = [](int status) {
		return builtin_result{status, control_flow::normal, 1, failure_kind::operational};
	};
	if (list) {
		list_signals();
		return answer(0);
	}
	if (print && actions) {
		report("trap: cannot specify both -p and -P");
		return answer(kUsage);
	}
	if (*operands == nullptr) {
		if (actions) {
			report("trap: -P requires at least one signal name");
			return answer(kUsage);
		}
		for (int signo = 0; signo < kMaxSignal; ++signo)
			print_trap(state, signo, false);
		for (const int signo : {kDebugTrap, kZerrTrap, kReturnTrap})
			print_trap(state, signo, false);
		return answer(0);
	}
	int status = 0;
	for (; *operands != nullptr; ++operands) {
		const int signo = condition_named(state, *operands);
		if (signo < 0) {
			report("trap: %s: bad signal", *operands);
			status = 1;
		} else if (!actions) {
			print_trap(state, signo, false);
		} else if (const std::string_view command = state.signals().cannot_be_trapped(signo)
		                                                ? std::string_view{}
		                                                : state.signals().trap_command(signo);
		           !command.empty() || state.signals().disposition_of(signo) == disposition::ignore) {
			std::fwrite(command.data(), 1, command.size(), stdout);
			std::fputc('\n', stdout);
		}
	}
	return answer(status);
}

// `trap`'s one option. The OPERAND grammar after it - a lone `-` for reset, a
// numeric first operand making every operand a condition - is untouched and stays
// below; only the option scan moved into the table.
struct trap_opts {
	bool print_defaults = false;  // -p
	bool list = false;            // -l, bash's
	bool actions = false;         // -P, bash's
};

constexpr auto kTrap = args::spec<trap_opts>(
	args::option{'p', args::field<&trap_opts::print_defaults>}
		.help("include conditions left at their default disposition"));

constexpr auto kBashTrap = args::spec<trap_opts>(
	args::option{'l', args::field<&trap_opts::list>}.help("list the signals with their numbers"),
	args::option{'p', args::field<&trap_opts::print_defaults>}.help("print the traps that are set"),
	args::option{'P', args::field<&trap_opts::actions>}.help("print a trap's action alone"));

builtin_result builtin_trap(shell_state& state, char** argv) {
	signal_state& sigs = state.signals();

	// Options first. `-p` prints defaults too; `--` ends the options, which is what
	// lets `trap -- '- trapped' USR1` set a command that starts with a hyphen.
	//
	// AN OPTION `trap` DOES NOT HAVE is a usage error (#73), and the table is now
	// what says so: the loop this replaces broke out here, so `-Z` silently became
	// the ACTION STRING and `trap -Z x INT` went on to read `x` as a condition and
	// report `x: bad signal` at status 1 - a diagnostic about the wrong operand,
	// and not fatal. POSIX XCU 2.8.1 makes it a UTILITY SYNTAX ERROR, which in a
	// SPECIAL builtin exits a non-interactive shell.
	//
	// A BARE HYPHEN is `trap`'s reset ACTION and not an option, and every
	// `trap - SIG` in both test suites depends on it - the parser knows a one-
	// character word is an operand, so this no longer needs its own guard.
	const bool bash = state.current_emulation().shell == emulation::bash;
	const auto parsed = bash ? args::parse(kBashTrap, argv) : args::parse(kTrap, argv);
	if (parsed.err)
		return {report_option_error("trap", parsed.err)};
	const bool include_default = parsed.opts.print_defaults;
	size_t i = static_cast<size_t>(parsed.rest - argv);

	if (bash && (argv[i] == nullptr || include_default || parsed.opts.list || parsed.opts.actions))
		return print_bash_traps(state, argv + i, parsed.opts.list, include_default,
		                        parsed.opts.actions);

	// `trap`, `trap -p` and `trap -p SIG...` all PRINT rather than set. Only the
	// presence of an action operand makes this a setting call, and after `-p` there
	// is no action - the operands are conditions to report.
	if (argv[i] == nullptr || include_default) {
		if (argv[i] == nullptr) {
			for (int signo = 0; signo < kTrapConditions; ++signo)
				if (signo != kReturnTrap &&
				    (signo != kDebugTrap || state.current_emulation().shell != emulation::sh))
					print_trap(state, signo, include_default);
			return trap_condition_status(0);
		}
		int status = 0;
		for (; argv[i] != nullptr; ++i) {
			const int signo = condition_named(state, argv[i]);
			if (signo < 0) {
				report("trap: %s: bad signal", argv[i]);
				status = 1;
				continue;
			}
			print_trap(state, signo, include_default);
		}
		// The listing form reaches the same lookup as the setting form below and takes
		// the same answer for the same reason; a condition that named no signal must
		// not depend on which spelling of `trap` asked about it.
		return trap_condition_status(status);
	}

	// `trap - SIG...` resets; `trap '' SIG...` ignores; `trap 'cmd' SIG...` sets.
	const std::string_view action{argv[i]};
	size_t first_signal = i + 1;
	bool reset_only = false;
	if (action == "-") {
		reset_only = true;
	} else if (is_unsigned_integer(action)) {
		// The POSIX rule: a numeric first operand makes every operand a condition.
		reset_only = true;
		first_signal = i;
	} else if (argv[i + 1] == nullptr &&
	           (!state.like_zsh() || signal_state::trap_condition_number(action) >= 0)) {
		if (bash && condition_named(state, argv[i]) < 0)
			return trap_usage();
		// `trap INT` with nothing after it. POSIX specifies only the numeric form,
		// so this stays conditional on there being no further operands - otherwise
		// `trap INT USR1` would stop meaning "run the command INT on USR1".
		reset_only = true;
		first_signal = i;
	}

	// zsh's `trap -` with no condition: every trap back to its default.
	if (reset_only && argv[first_signal] == nullptr) {
		if (bash)
			return trap_usage();
		const emulation shell = state.current_emulation().shell;
		if (shell == emulation::zsh || shell == emulation::lesh)
			for (int signo = 0; signo < kTrapConditions; ++signo)
				if (sigs.disposition_of(signo) != disposition::default_action &&
				    state.change_trap(signo, shell_state::trap_change::reset))
					return {0};
		return trap_condition_status(0);
	}

	int status = 0;
	for (size_t s = first_signal; argv[s] != nullptr; ++s) {
		const int signo = condition_named(state, argv[s]);
		if (signo < 0) {
			report("trap: %s: bad signal", argv[s]);
			status = 1;
			continue;
		}
		if (signo == kZerrTrap)
			sigs.set_err_spelling(bash || std::string_view{argv[s]} == "ERR");
		// zsh's LOCAL_TRAPS (#286), a TRAPxxx function this replaces and the
		// call a zsh EXIT trap belongs to: shell_state's one door.
		// A lazy fork's parent (#331 phase 4) changes nothing more: its child
		// does it all.
		bool left = false;
		if (reset_only)
			left = state.change_trap(signo, shell_state::trap_change::reset);
		else if (action.empty())
			left = state.change_trap(signo, shell_state::trap_change::ignore);
		else
			left = state.change_trap(signo, shell_state::trap_change::command, action);
		if (left) [[unlikely]]
			return {0};
	}
	return trap_condition_status(status);
}

// 2, as for any other builtin's usage error, and what dash answers for every
// malformed `kill` line. Distinct from 1, which this builtin keeps for a kill(2)
// the SYSTEM refused: the command was well formed and the shell did ask.
constexpr int kKillUsageError = 2;

builtin_result kill_usage() {
	report("kill: usage: kill -s signal_name pid... | "
	       "kill -signal_name pid... | kill -l [exit_status]");
	return {kKillUsageError};
}

// `kill -l EXIT_STATUS`: POSIX's inverse of `kill -s`, and a gap here is not
// local. The suite's own run-test.sh renders every signalled exit with
// `kill -l "$actual_exit_status"`, and kill1-p.tst asserts both readings of the
// one operand - `kill -l 9` is KILL, and `kill -l $?` after a child died of
// SIGKILL is also KILL.
//
// The two readings never collide, because NSIG is 32 on macOS and 65 on glibc and
// a shell reports a signalled child as 128+n: at or below 128 the operand is a
// signal number, above it the 128 comes back off. `kill -l 128` is therefore an
// error, not EXIT - signal 0 is the null signal and has no name. dash agrees on
// every one of those.
builtin_result kill_list_one(const char* operand) {
	// Both ways the parse can fail take the SAME answer here, because both describe
	// an operand that names no signal: `kill -l notanumber` and
	// `kill -l 99999999999999999999` are the one diagnostic the reading below would
	// reach anyway, arrived at without overflowing an int on the way (#63).
	const numeric_result parsed = parse_integer(operand, numeric_site::kill_list_operand);
	if (parsed.status != numeric_parse::ok) {
		report("kill: %s: not a signal number or exit status",
		       operand);
		return {kKillUsageError};
	}
	const int value = static_cast<int>(parsed.value);
	const int signo = value > 128 ? value - 128 : value;
	const std::string_view name = signal_state::signal_name(signo);
	if (signo <= 0 || name.empty()) {
		report("kill: %s: not a signal number or exit status",
		       operand);
		return {kKillUsageError};
	}
	std::printf("%.*s\n", static_cast<int>(name.size()), name.data());
	return {0};
}

// `0` leads the list because the null signal is a legal `kill -s` operand and has
// no name of its own; printing `EXIT` there would be a category error - EXIT is a
// `trap` condition, not something you can send. dash prints exactly this, one name
// per line, in numeric order.
builtin_result kill_list_all() {
	std::puts("0");
	for (int i = 1; i < kMaxSignal; ++i) {
		const std::string_view name = signal_state::signal_name(i);
		if (!name.empty())
			std::printf("%.*s\n", static_cast<int>(name.size()), name.data());
	}
	return {0};
}

// A pid operand, read strictly. This is what `std::atoi` was doing instead, and a
// missing operand was only the QUIETEST member of the family it let through: atoi
// answers 0 for `notanumber`, for `--`, for `%1` and for `0x10`, and kill(0, sig)
// signals THE WHOLE PROCESS GROUP - so `kill -s TERM notanumber` killed the shell
// and everything beside it, and `kill -s TERM -1` asked the kernel to signal every
// process the user owns. Neither of those is a diagnostic being missed; they are
// the wrong syscall being made (#45).
//
// dash's tolerances are copied deliberately rather than tightened: surrounding
// blanks, a leading `+` and leading zeros are all accepted, because dash is the
// POSIX floor and a script may already rely on `kill "$pid_with_spaces"`. The
// range check is dash's too - it refuses a number it cannot hold rather than
// wrapping onto some unrelated process.
bool read_pid_operand(const char* operand, pid_t& out) {
	// A NEGATIVE pid names a process group, and POSIX writes it after `--` -
	// `kill -s HUP -- -$pgid`, which is the form kill4-p.tst uses. A bare `-$pgid`
	// is an option as far as the option scan is concerned, and is refused there.
	// The surrounding blanks and the leading `+` are dash's tolerances, copied
	// deliberately rather than tightened, and they live in the policy table's
	// `kill_pid_operand` row now that every site's tolerances are stated together.
	const numeric_result parsed = parse_integer(operand, numeric_site::kill_pid_operand);
	if (parsed.status != numeric_parse::ok)
		return false;   // dash refuses a pid it cannot hold rather than wrapping
	out = static_cast<pid_t>(parsed.value);
	return true;
}

// The second seam between a representational range and a platform type. The table
// says a pid is an `int`, which it is everywhere lesh builds; a platform with a
// wider pid_t would merely be refused a pid it could have held, and one with a
// NARROWER pid_t would be handed a value that does not fit - so only that
// direction is an error.
static_assert(std::numeric_limits<pid_t>::max() >=
                  policy_for(numeric_site::kill_pid_operand).high,
              "a pid_t must hold every value the kill_pid_operand range admits");

// POSIX gives `kill` exactly two forms: a signal specification followed by AT
// LEAST ONE pid, and `-l [exit_status]`. Every other spelling is a usage error,
// and saying so is the whole point of this reading - `kill -s TERM` used to
// signal nothing and report SUCCESS, the stub-that-succeeds shape that has now
// cost this project five debugging sessions (`command`, `set -o pipefail`,
// `test`, `kill -l EXITSTATUS`, and this).
//
// One scan over argv rather than a check bolted onto the front of the old one:
// the old reading looked at argv[1] and argv[2] by hand and had no notion of
// where the OPERANDS began, which is why `kill -s` took the `s` for a signal name
// and `kill -s TERM --` sent SIGTERM to the shell's process group.
// `kill`'s two real options. `-SIGNAME` and `-9` are NOT among them: they are
// signals standing in option position, which is why yash and zsh both refuse to
// route `kill` through their shared parsers at all (research S4.1, S4.2).
//
// THIS TREE ROUTES IT, and the fall-through is explicit rather than a hole in a
// loop: the table owns `-l`, `-s NAME` in both attachment forms, `--` and the
// operand boundary, and a word the table REFUSES is re-read as the signal. That
// is a per-utility policy on ONE error kind - unknown_option - and `kill` is the
// only utility in the tree that has it. Everything else the table refuses (a
// missing argument to `-s`) is still a usage error.
struct kill_opts {
	bool list = false;            // -l
	std::string_view signal{};    // -s NAME, attached or separate
};

constexpr auto kKill = args::spec<kill_opts>(
	args::option{'l', args::field<&kill_opts::list>}
		.help("write the signal names rather than send one"),
	args::option{'s', args::field<&kill_opts::signal>, args::value("SIGNAL")}
		.help("the signal to send, by name or by number"));

namespace {

// A signal by zsh's name for it: any case, with or without SIG, never a number.
int zsh_signal_named(const char* text) {
	tl::string name;
	for (const char* c = text; *c != '\0'; ++c)
		name += *c >= 'a' && *c <= 'z' ? static_cast<char>(*c - 'a' + 'A') : *c;
	if (name.empty() || (name[0] >= '0' && name[0] <= '9'))
		return -1;
	const int signo = signal_state::signal_number(name.view());
	return signo > 0 ? signo : -1;
}

// zsh's `kill`: `-n N`, any signal name in any case, `-l` over every operand -
// a number, an exit status or a wait status to its name, a name to its number -
// and one more in the status for every operand that failed.
[[gnu::cold]] builtin_result zsh_kill(shell_state& state, char** argv) {
	const auto unknown = [](const char* name, bool hint) -> builtin_result {
		report_zsh("kill", "unknown signal: SIG%s", name);
		if (hint)
			report_zsh("kill", "type kill -l for a list of signals");
		return {1};
	};
	int signo = SIGTERM;
	size_t i = 1;
	if (argv[1] != nullptr && argv[1][0] == '-' && std::strcmp(argv[1], "--") != 0) {
		const char* const word = argv[1] + 1;
		i = 2;
		if (std::strcmp(word, "l") == 0) {
			if (argv[2] == nullptr) {
				bool any = false;
				for (int s = 1; s < kMaxSignal; ++s)
					if (const std::string_view name = signal_state::signal_name(s); !name.empty()) {
						std::printf("%s%.*s", any ? " " : "", static_cast<int>(name.size()), name.data());
						any = true;
					}
				std::putchar('\n');
				return {0};
			}
			int failed = 0;
			for (; argv[i] != nullptr; ++i) {
				const numeric_result parsed = parse_integer(argv[i], numeric_site::kill_pid_operand);
				if (parsed.status == numeric_parse::ok) {
					int value = static_cast<int>(parsed.value);
					if (WIFSIGNALED(value))
						value = WTERMSIG(value);
					else if (WIFSTOPPED(value))
						value = WSTOPSIG(value);
					const std::string_view name =
						value > 0 ? signal_state::signal_name(value) : std::string_view{};
					if (name.empty())
						std::printf("%d\n", value);
					else
						std::printf("%.*s\n", static_cast<int>(name.size()), name.data());
				} else if (const int number = zsh_signal_named(argv[i]); number > 0) {
					std::printf("%d\n", number);
				} else {
					(void)unknown(argv[i], false);
					++failed;
				}
			}
			return {failed};
		}
		if (word[0] == 'n' && word[1] == '\0') {
			if (argv[2] == nullptr) {
				report_zsh("kill", "-n: argument expected");
				return {1};
			}
			const numeric_result parsed = parse_integer(argv[2], numeric_site::kill_pid_operand);
			if (parsed.status != numeric_parse::ok) {
				report_zsh("kill", "invalid signal number: %s", argv[2]);
				return {1};
			}
			signo = static_cast<int>(parsed.value);
			i = 3;
		} else if (word[0] == 's' && (word[1] == '\0' || zsh_signal_named(word) < 0)) {
			const char* const name = word[1] != '\0' ? word + 1 : argv[2];
			if (name == nullptr) {
				report_zsh("kill", "-s: argument expected");
				return {1};
			}
			if (word[1] == '\0')
				i = 3;
			signo = std::strcmp(name, "0") == 0 ? 0 : zsh_signal_named(name);
			if (signo < 0)
				return unknown(name, true);
		} else if (word[0] >= '0' && word[0] <= '9') {
			const numeric_result parsed = parse_integer(word, numeric_site::kill_pid_operand);
			if (parsed.status != numeric_parse::ok) {
				report_zsh("kill", "invalid signal number: %s", word);
				return {1};
			}
			signo = static_cast<int>(parsed.value);
		} else {
			signo = zsh_signal_named(word);
			if (signo < 0)
				return unknown(word, true);
		}
	}
	if (argv[i] != nullptr && std::strcmp(argv[i], "--") == 0)
		++i;
	if (argv[i] == nullptr) {
		report_zsh("kill", "not enough arguments");
		return {1};
	}
	int failed = 0;
	for (; argv[i] != nullptr; ++i) {
		pid_t pid = 0;
		if (argv[i][0] == '%') {
			failed += state.signal_job(argv[i], signo) != 0 ? 1 : 0;
		} else if (!read_pid_operand(argv[i], pid)) {
			report_zsh("kill", "illegal pid: %s", argv[i]);
			++failed;
		} else if (::kill(pid, signo) != 0) {
			const int error = errno;
			tl::string what{"kill "};
			what.append(argv[i]);
			what.append(" failed");
			report_zsh_reason("kill", what.view(), error);
			++failed;
		}
	}
	state.signals().note_in_builtin();
	return {failed};
}

// A signal as bash reads one: a number it has, or a name in any case, with or
// without SIG. `EXIT` is zero, as the number is.
int bash_signal(const char* text) {
	if (is_unsigned_integer(text)) {
		const numeric_result parsed = parse_integer(text, numeric_site::kill_pid_operand);
		return parsed.status == numeric_parse::ok && parsed.value < kMaxSignal
		           ? static_cast<int>(parsed.value)
		           : -1;
	}
	constexpr std::string_view exit_name = "exit";
	size_t same = 0;
	while (same < exit_name.size() && (text[same] | 0x20) == exit_name[same])
		++same;
	return same == exit_name.size() && text[same] == '\0' ? 0 : zsh_signal_named(text);
}

[[gnu::cold]] builtin_result bash_kill_list(char** operand) {
	if (*operand == nullptr) {
		int column = 0;
		for (int s = 1; s < kMaxSignal; ++s)
			if (const std::string_view name = signal_state::signal_name(s); !name.empty()) {
				++column;
				std::printf("%2d) SIG%.*s%s", s, static_cast<int>(name.size()), name.data(),
				            column % 5 == 0 ? "\n" : "\t");
			}
		if (column % 5 != 0)
			std::putchar('\n');
		return {0};
	}
	int status = 0;
	for (; *operand != nullptr; ++operand) {
		const numeric_result parsed = parse_integer(*operand, numeric_site::kill_pid_operand);
		if (parsed.status == numeric_parse::ok) {
			const long long value = parsed.value > 128 ? parsed.value - 128 : parsed.value;
			const std::string_view name =
				value >= 0 && value < kMaxSignal ? signal_state::signal_name(static_cast<int>(value)) : std::string_view{};
			if (!name.empty()) {
				std::printf("%.*s\n", static_cast<int>(name.size()), name.data());
				continue;
			}
		} else if (const int signo = bash_signal(*operand); signo >= 0) {
			std::printf("%d\n", signo);
			continue;
		}
		std::fflush(stdout);
		report("kill: %s: invalid signal specification", *operand);
		status = 1;
	}
	return {status};
}

// bash's `kill`: `-n N` and `-L` too, a signal name in any case, and success
// when one process at least was signalled.
[[gnu::cold]] builtin_result bash_kill(shell_state& state, char** argv) {
	const auto usage = []() -> builtin_result {
		std::fputs("kill: usage: kill [-s sigspec | -n signum | -sigspec] pid | jobspec ... "
		           "or kill -l [sigspec]\n",
		           stderr);
		return {kKillUsageError};
	};
	const char* named = "TERM";
	bool list = false;
	bool seen = false;
	char** word = argv + 1;
	for (; *word != nullptr && (*word)[0] == '-'; ++word) {
		const char* const w = *word + 1;
		const bool alone = w[0] != '\0' && w[1] == '\0';
		if (alone && (w[0] == 'l' || w[0] == 'L')) {
			list = true;
		} else if (alone && (w[0] == 's' || w[0] == 'n')) {
			if (word[1] == nullptr) {
				report("kill: -%c: option requires an argument", w[0]);
				return {1};
			}
			named = *++word;
		} else if (alone && w[0] == '-') {
			++word;
			break;
		} else if (alone && w[0] == '?') {
			return usage();
		} else if ((w[0] == 's' && bash_signal(w) < 0 && w[1] != '\0') ||
		           (w[0] == 'n' && w[1] >= '0' && w[1] <= '9')) {
			named = w + 1;
		} else if (!seen) {
			named = w;
			seen = true;
		} else {
			break;
		}
	}
	if (list)
		return bash_kill_list(word);
	const int signo = bash_signal(named);
	if (signo < 0) {
		report("kill: %s: invalid signal specification", named);
		return {1};
	}
	if (*word == nullptr)
		return usage();
	bool sent = false;
	for (; *word != nullptr; ++word) {
		pid_t pid = 0;
		if (**word == '%')
			sent = state.signal_job(*word, signo) == 0 || sent;
		else if (!read_pid_operand(*word, pid))
			report("kill: `%s': not a pid or valid job spec", *word);
		else if (::kill(pid, signo) != 0)
			report("kill: (%d) - %s", static_cast<int>(pid), std::strerror(errno));
		else
			sent = true;
	}
	return {sent ? 0 : 1};
}

} // namespace

builtin_result builtin_kill(shell_state& state, char** argv) {
	if (state.like_zsh())
		return zsh_kill(state, argv);
	if (state.current_emulation().shell == emulation::bash)
		return bash_kill(state, argv);
	const char* signal_operand = nullptr;
	bool list = false;
	// POSIX XCU 1.4: `--` ends the options. `first_operand` cannot serve here - it
	// answers for a utility whose `--` can only be argv[1], and `kill`'s comes
	// after the signal option - which is why this walks the words.
	char** cur = argv;
	for (;;) {
		kill_opts o;
		const option_word step = next_option_word(kKill, cur, o);
		if (step.err) {
			if (step.err.kind == args::error_kind::unknown_option) {
				// `-TERM`, `-15`, and also `kill -x 1` or `kill -n 9 $$`: the word is
				// taken as a signal and VALIDATED below, so an option this tree does
				// not have is refused by name rather than silently taken for a pid.
				signal_operand = cur[1] + 1;
				cur += 1;
				continue;
			}
			// `kill -s` with nothing after it names no signal. It used to fall
			// through to the `-NAME` reading, which took the `s` for the name and
			// reported `s: bad signal` - a diagnostic about the wrong thing.
			return kill_usage();
		}
		if (o.list)
			list = true;
		// NULL data is "no -s"; an empty view is `-s ''`, which names no signal
		// and is refused below rather than taken for SIGTERM (#273 B-14).
		if (o.signal.data() != nullptr)
			signal_operand = o.signal.data();  // a view into argv, nul-terminated
		cur += step.consumed;
		if (step.done)
			break;
	}
	size_t i = static_cast<size_t>(cur + 1 - argv);

	if (list) {
		// dash reads only the first operand and ignores the rest.
		if (argv[i] == nullptr)
			return kill_list_all();
		const builtin_result one = kill_list_one(argv[i]);
		return one;
	}

	int signo = SIGTERM;
	if (signal_operand != nullptr) {
		signo = signal_state::signal_number(signal_operand);
		// `EXIT` is a `trap` CONDITION and not something you can send, so the name
		// resolving to 0 is not the same answer as the number 0 - which is the null
		// signal and a legal operand. `kill -s EXIT $$` reported success having sent
		// nothing; the same category error `kill -l` refuses at the other end.
		if (signo == kExitTrap && !is_unsigned_integer(signal_operand))
			signo = -1;
		if (signo < 0) {
			// Naming the operand matters: the whole of issue #38 presented itself as
			// this message with nothing in it to say WHICH signal the shell had never
			// heard of.
			report("kill: %s: bad signal", signal_operand);
			return {kKillUsageError};
		}
	}
	// The ticket's case, and the reason for all of the above: a signal with no pid.
	if (argv[i] == nullptr)
		return kill_usage();

	int status = 0;
	for (; argv[i] != nullptr; ++i) {
		if (argv[i][0] == '%') {
			if (const int failed = state.signal_job(argv[i], signo); failed != 0)
				status = failed;
			continue;
		}
		pid_t pid = 0;
		if (!read_pid_operand(argv[i], pid)) {
			report("kill: %s: not a process id", argv[i]);
			status = kKillUsageError;
			continue;
		}
		if (::kill(pid, signo) != 0) {
			report("kill: %s: %s", argv[i], std::strerror(errno));
			// A usage error already reported outranks this one: dash answers 2 for a
			// line it refused to run and 1 only for one the system refused.
			if (status == 0)
				status = 1;
		}
	}
	return {status};
}

// --- read --------------------------------------------------------------------

// One byte at a time, from FD 0, never through stdio. Two bugs in one line.
//
// `read` used to call std::fgetc(stdin). `main` slurps a script with
// read_all(std::cin), which drains fd 0 to EOF and latches the FILE*'s EOF
// indicator; a here-document then dup2()s a fresh pipe onto fd 0, but fgetc kept
// reporting EOF and kept its own stale buffer position. Every `read` in a script
// fed on STANDARD INPUT therefore failed with nothing assigned, while the same
// script run as a FILE worked - which is what scored read-p.tst 1/32 against
// dash's 31/32, since the yash harness always pipes the script in.
//
// And a buffered FILE* over-reads: POSIX requires `read` to consume no more of
// its input than the line it needs, which read-p.tst's "read does not read more
// than needed" asserts by running `cat` straight after it. A block-buffered
// stream would have swallowed that line too.
//
// AND THE HOST IS TOLD BEFORE EACH ONE OF THEM (#209, phase 2b of #145). `read`
// is the shell's one builtin that blocks for as long as a user is willing to
// think, and on the thread that also is the line editor - so it says
// `await_readable(0)` first, which for a non-interactive shell is an indirect
// call to a `return` and for an interactive one is the execution fiber parking
// while the loop keeps turning. BEFORE EACH read and not once per line: a byte
// is the unit this loop works in, the second byte of a line may be minutes after
// the first, and the await returns at once whenever the descriptor already has
// something (which, mid-line, it always does).
//
// WHAT IT IS NOT is an error path. EOF and EBADF from a closed fd are decided
// exactly where they always were, by the read.
//
// A SIGNAL IS ANSWERED IN THE WAIT, wherever it lands (#242, #472):
//
//   - a keyboard interrupt that abandons the command ends `read`: nothing is
//     assigned, and the command boundary after it answers the interrupt. In a
//     `$( )` or `( )` the shell runs in itself a SIGINT always does: the forked
//     body would have died of it;
//   - a trap runs AT ONCE and the wait goes on, with what was read so far kept,
//     as in zsh and bash. bash keeps SIGCHLD's for afterwards;
//   - in the sh preset a trapped signal ends `read` with status 1 and what was
//     read assigned, and the trap runs after it, as in dash.
//
// Any other - ignored by a trap being run, a layer's shell's - waits for the
// boundary, and is no longer fresh once it has been looked at.
//
// Nothing of this is asked when no handler is installed and nothing is pending:
// then a byte costs the host's wait and the read.
enum class wait_answer { none, interrupted, trapped, run };

wait_answer answer_to_signals(const shell_state& state) {
	const signal_state& signals = state.signals();
	if (hung_up())
		return wait_answer::interrupted;
	if (!signals.any_pending()) [[likely]]
		return wait_answer::none;
	// What was read is more than the shell may hold (#493): the boundary's work
	// reports it, and the command goes with it.
	if (tl::memory_limit::passed()) [[unlikely]]
		return wait_answer::run;
	if (g_stage_news != 0) [[unlikely]]
		return wait_answer::run;  // #523
	const bool layered = state.layer_depth() != 0;
	if (signals.pending(SIGINT) && signals.interrupts_command(SIGINT))
		return wait_answer::interrupted;
	if (layered)
		return signals.fresh(SIGINT) ? wait_answer::interrupted : wait_answer::none;
	const emulation shell = state.current_emulation().shell;
	for (int s = 1; s < kMaxSignal; ++s)
		if (signals.fresh(s) && signals.disposition_of(s) == disposition::handler &&
		    !(s == SIGCHLD && shell == emulation::bash))
			return shell == emulation::sh ? wait_answer::trapped : wait_answer::run;
	return wait_answer::none;
}

void guard_the_echo() noexcept;

// What the wait makes of the signals that are there; `byte` when it goes on.
byte_read answer_signals(shell_state& state, wait_answer answer) {
	switch (answer) {
		case wait_answer::none: return byte_read::byte;
		case wait_answer::interrupted: return byte_read::interrupted;
		case wait_answer::trapped: return byte_read::trapped;
		case wait_answer::run: break;
	}
	const shell_state::trap_in_wait after = state.run_traps_in_wait();
	guard_the_echo();
	return after == shell_state::trap_in_wait::goes_on ? byte_read::byte
	       : after == shell_state::trap_in_wait::ends  ? byte_read::trapped
	                                                   : byte_read::left;
}

// What the last stage at a prompt (#523) knows of its standard input, so that
// `| while read l` asks nothing for each line or byte. Good while no standard
// stream moves: `read y </dev/tty` puts the terminal there.
//
// `left` is how many bytes may be read without asking whether one is there. When
// it is too high, because someone else read them, the host has no turn while the
// shell waits in read(2), which a signal cuts all the same.
struct stage_input {
	uint64_t generation = 0;
	int left = 0;
	bool terminal = false;

	[[nodiscard]] bool knows(const shell_state& state, int fd) const noexcept {
		return fd == STDIN_FILENO && generation == state.context_generation();
	}
	[[nodiscard]] bool take(const shell_state& state, int fd) noexcept {
		if (left == 0 || !knows(state, fd))
			return false;
		--left;
		return true;
	}
	// One of them is about to be read.
	void count(const shell_state& state, int fd) noexcept {
		int there = 0;
		if (knows(state, fd) && !terminal)
			left = ::ioctl(fd, FIONREAD, &there) == 0 && there > 1 ? there - 1 : 0;
	}
};
stage_input g_stage_input;

[[gnu::noinline]] byte_read read_byte_answering(shell_state& state, int fd, char& c) {
	for (;;) {
		if (const byte_read over = answer_signals(state, answer_to_signals(state));
		    over != byte_read::byte)
			return over;
		interruptible_wait wait{fd};
		if (answer_to_signals(state) != wait_answer::none)
			continue;
		if (g_stage_watch == 0 || !g_stage_input.take(state, fd)) {
			state.cooperation().await_readable(fd);
			if (wait.cut())
				continue;
			if (answer_to_signals(state) != wait_answer::none)
				continue;
			if (g_stage_watch != 0)
				g_stage_input.count(state, fd);
		}
		before_blocking();
		const ssize_t n = ::read(fd, &c, 1);
		if (n == 1)
			return byte_read::byte;
		if (!wait.cut() && (n == 0 || errno != EINTR)) {
			// A Ctrl-C ends the pipe before it can be told from its end (#523).
			if (g_stage_watch != 0 && state.stage_input_ended()) [[unlikely]]
				continue;
			return byte_read::end;
		}
	}
}
} // namespace

bool stage_fd_is_terminal(const shell_state& state, int fd) noexcept {
	if (!g_stage_input.knows(state, fd)) {
		const bool terminal = ::isatty(fd) != 0;
		if (fd != STDIN_FILENO)
			return terminal;
		g_stage_input = {state.context_generation(), 0, terminal};
	}
	return g_stage_input.terminal;
}

byte_read read_byte(shell_state& state, int fd, char& c) {
	if (g_caught != 0 || g_any_pending != 0) [[unlikely]]
		return read_byte_answering(state, fd, c);
	state.cooperation().await_readable(fd);
	ssize_t n = 0;
	while ((n = ::read(fd, &c, 1)) < 0 && errno == EINTR) {
	}
	return n == 1 ? byte_read::byte : byte_read::end;
}

byte_read read_some(shell_state& state, int fd, char* into, size_t size, ssize_t& got) {
	for (;;) {
		if (const byte_read over = answer_signals(state, answer_to_signals(state));
		    over != byte_read::byte)
			return over;
		interruptible_wait wait{fd};
		if (answer_to_signals(state) != wait_answer::none)
			continue;
		state.cooperation().await_readable(fd);
		if (wait.cut() || answer_to_signals(state) != wait_answer::none)
			continue;
		before_blocking();
		got = ::read(fd, into, size);
		const int error = errno;
		if (got > 0 || (!wait.cut() && (got == 0 || error != EINTR))) {
			wait.finish();
			if (got == 0 && g_stage_watch != 0 && state.stage_input_ended()) [[unlikely]]
				continue;
			errno = error;
			return byte_read::byte;
		}
	}
}

namespace {

// One line of input, as `read` needs it: the delimiter removed, backslashes
// resolved, and a parallel flag per character saying whether it came from an
// escape.
//
// The flags are not decoration. A backslash prevents field splitting, so
// `IFS=' -' read a b` on `A\ A B` must yield the fields `A A` and `B`: splitting
// has to know that this space arrived as `\ ` and is not a delimiter. Resolving
// the escapes first and splitting afterwards loses exactly that.
struct input_line {
	tl::string text;
	tl::string escaped;  // '\1' where text[i] came from a backslash escape
	bool at_eof = false;  // input ended before the delimiter was seen
	byte_read over = byte_read::byte;  // what ended it, when no delimiter did
};

// WHERE A LINE'S BYTES COME FROM. Another process may read on after `read`, so no
// byte past the line may stay taken: from a pipe or a terminal they come one at a
// time (byte_source), and from a regular file in blocks (block_source), the
// offset put back after the delimiter, as bash does (#334). A pipe nobody reads
// after this `read` comes in blocks too (#508): with a byte taken from a full
// pipe its writer is woken for the room of one byte, up to a context switch per
// byte.
struct byte_source {
	shell_state& state;
	int fd;
	byte_read next(char& c) noexcept { return read_byte(state, fd, c); }
	static constexpr std::string_view plain(char, bool) noexcept { return {}; }
};

class block_source : private unwind_canary::guard {
public:
	block_source(shell_state& state, int fd, bool own_pipe) noexcept
		: _state(state), _fd(fd), _own_pipe(own_pipe) {}
	block_source(const block_source&) = delete;
	block_source& operator=(const block_source&) = delete;
	~block_source() {
		if (_at < _end && !_own_pipe)
			(void)::lseek(_fd, static_cast<off_t>(_at) - static_cast<off_t>(_end), SEEK_CUR);
	}

	byte_read next(char& c) noexcept {
		if (_at < _end) {
			c = _block[_at++];
			return byte_read::byte;
		}
		return fill(c);
	}
	// What the block still holds before `stop`, and before a backslash when
	// that is not `raw`: the plain part of the line, taken at once.
	std::string_view plain(char stop, bool raw) noexcept {
		std::string_view held{_block + _at, _end - _at};
		held = held.substr(0, held.find(stop));
		if (!raw)
			held = held.substr(0, held.find('\\'));
		_at += static_cast<uint32_t>(held.size());
		return held;
	}

private:
	byte_read fill(char& c) noexcept {
		ssize_t n = 0;
		if (_own_pipe) {
			if (const byte_read over = read_some(_state, _fd, _block, _size, n);
			    over != byte_read::byte)
				return over;
		} else {
			if (g_caught != 0 || g_any_pending != 0)
				return read_byte(_state, _fd, c);
			_state.cooperation().await_readable(_fd);
			while ((n = ::read(_fd, _block, _size)) < 0 && errno == EINTR) {
			}
		}
		if (n <= 0)
			return byte_read::end;
		_at = 1;
		_end = static_cast<uint32_t>(n);
		_size = sizeof _block;  // a long line
		c = _block[0];
		return byte_read::byte;
	}

	shell_state& _state;
	int _fd;
	bool _own_pipe;
	uint32_t _at = 0;
	uint32_t _end = 0;
	uint32_t _size = 256;
	char _block[4096];  // written before it is read
};

// A pipe costs the question only once in so many lines: an answer that has gone
// stale makes the next lines slower, never wrong.
bool reads_in_blocks(int fd) noexcept {
	static int asked = -1;
	static int skipped = 0;
	if (fd == asked && ++skipped < 64)
		return false;
	struct stat st {};
	if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
		asked = -1;
		return true;
	}
	asked = fd;
	skipped = 0;
	return false;
}

// Into `line`, emptied first: the caller's buffers, kept between reads (#350).
// `delimiter` is one character, of one byte or (zsh's `-d £`) several: a
// multibyte one ends the line when its last byte completes it.
// `zsh`: a backslash before the delimiter, whatever it is, joins the lines, and
// before a newline that is not the delimiter only takes itself away.
template <typename Source>
void read_line_from(Source& source, std::string_view delimiter, bool raw, bool zsh, input_line& line) {
	line.text.clear();
	line.escaped.clear();
	line.at_eof = false;
	line.over = byte_read::byte;
	const char last = delimiter.back();
	for (;;) {
		if (const std::string_view plain = source.plain(last, raw); !plain.empty()) {
			line.text += plain;
			line.escaped.reserve(line.text.capacity());
			line.escaped.resize(line.text.size());
		}
		char c = '\0';
		if (const byte_read got = source.next(c); got != byte_read::byte) {
			line.at_eof = true;
			line.over = got;
			break;
		}
		if (c == last) {
			if (delimiter.size() == 1)
				break;
			const size_t lead = delimiter.size() - 1;
			const std::string_view text = line.text.view();
			if (text.size() >= lead && text.substr(text.size() - lead) == delimiter.substr(0, lead) &&
			    line.escaped.view().substr(text.size() - lead).find('\1') == std::string_view::npos) {
				line.text.resize(text.size() - lead);
				line.escaped.resize(text.size() - lead);
				break;
			}
		}
		if (!raw && c == '\\') {
			char next = '\0';
			if (const byte_read got = source.next(next); got != byte_read::byte) {
				// "orphan backslash is ignored": a trailing backslash at end of input
				// contributes nothing rather than being kept as a literal.
				line.at_eof = true;
				line.over = got;
				break;
			}
			if (zsh ? next == last && delimiter.size() == 1 : next == '\n')
				continue;  // line continuation: the pair vanishes from the line
			line.text += next;
			line.escaped += '\1';
			continue;
		}
		line.text += c;
		line.escaped += '\0';
	}
}

// A trap that runs while `read` waits may read the same input.
bool a_trap_may_run(const shell_state& state) noexcept {
	if (g_caught == 0)
		return false;
	for (int s = 1; s < kMaxSignal; ++s)
		if (state.signals().disposition_of(s) == disposition::handler)
			return true;
	return false;
}

// `own_input`: nobody reads standard input after this `read`.
void read_input_line(shell_state& state, int fd, bool own_input, std::string_view delimiter,
                     bool raw, bool zsh, input_line& line) {
	const bool own_pipe = own_input && fd == STDIN_FILENO && !a_trap_may_run(state);
	if (own_pipe || reads_in_blocks(fd)) {
		block_source source{state, fd, own_pipe};
		read_line_from(source, delimiter, raw, zsh, line);
	} else {
		byte_source source{state, fd};
		read_line_from(source, delimiter, raw, zsh, line);
	}
}

// dash and bash drop a NUL that does not end the line.
void drop_nuls(input_line& line) {
	if (line.text.view().find('\0') == std::string_view::npos) [[likely]]
		return;
	size_t kept = 0;
	for (size_t i = 0; i < line.text.size(); ++i) {
		if (line.text[i] == '\0')
			continue;
		line.escaped.data()[kept] = line.escaped[i];
		line.text.data()[kept++] = line.text[i];
	}
	line.text.resize(kept);
	line.escaped.resize(kept);
}

// The same from the newest line of zsh's buffer stack; an empty stack is the end
// of the input.
[[gnu::noinline]] void read_set_aside(shell_state& state, bool raw, input_line& line) {
	line.text.clear();
	line.escaped.clear();
	line.over = byte_read::byte;
	tl::string text;
	line.at_eof = !state.pop_buffer(text) || text.empty();
	for (size_t i = 0; i < text.size(); ++i) {
		const bool escape = !raw && text[i] == '\\' && i + 1 < text.size();
		line.text += escape ? text[++i] : text[i];
		line.escaped += escape ? '\1' : '\0';
	}
}

bool is_ifs_at(const input_line& line, std::string_view ifs, size_t i) {
	return line.escaped[i] == '\0' && ifs.find(line.text[i]) != std::string_view::npos;
}

// The length of the IFS character at `i`, 0 for none. A byte below 0x80 is
// asked as `is_ifs_at` asks it; any other is the whole character there, which
// is an IFS character only when IFS holds it whole (zsh's `IFS=«`).
size_t ifs_length_at(const input_line& line, std::string_view ifs, size_t i) {
	if (static_cast<unsigned char>(line.text[i]) < 0x80) [[likely]]
		return is_ifs_at(line, ifs, i) ? 1 : 0;
	if (line.escaped[i] != '\0')
		return 0;
	const std::string_view text = line.text.view();
	const size_t length = grapheme::character_length(text, i);
	const std::string_view character = text.substr(i, length);
	for (size_t at = 0; at < ifs.size(); at += grapheme::character_length(ifs, at))
		if (ifs.substr(at, length) == character)
			return length;
	return 0;
}

// "IFS white space" is the subset of IFS that is space, tab or newline. POSIX
// treats it differently from the rest of IFS at both ends of the line and around
// a delimiter, which is the whole reason read-p.tst has twelve field-splitting
// cases rather than one.
bool is_ifs_space_at(const input_line& line, std::string_view ifs, size_t i) {
	const char c = line.text[i];
	return is_ifs_at(line, ifs, i) && (c == ' ' || c == '\t' || c == '\n');
}

struct line_field {
	size_t start = 0;
	size_t end = 0;
};

// zsh counts the empty field after a delimiter that ends the line, and reads an
// empty line as one empty field.
void split_line(const input_line& line, std::string_view ifs, bool zsh,
                tl::vector<line_field>& fields) {
	fields.clear();
	const size_t n = line.text.size();
	size_t at = 0;
	while (at < n && is_ifs_space_at(line, ifs, at))
		++at;  // leading IFS white space is not a delimiter
	while (at < n) {
		const size_t start = at;
		size_t delimiter = 0;
		while (at < n && (delimiter = ifs_length_at(line, ifs, at)) == 0)
			++at;
		fields.push_back({start, at});
		// ONE delimiter is IFS white space, then at most one non-white-space IFS
		// character, then more IFS white space. A delimiter that runs to the end of
		// the line yields NO trailing empty field: `IFS=' -' read a b c` on
		// `A-B-C - ` gives exactly three fields, which is read-p.tst's "exact number
		// of fields with non-whitespace IFS". A non-white-space IFS character at the
		// START does yield an empty field, which is why only one of the two ends is
		// special-cased.
		while (at < n && is_ifs_space_at(line, ifs, at))
			++at;
		if (at < n && (delimiter = ifs_length_at(line, ifs, at)) != 0) {
			at += delimiter;
			while (at < n && is_ifs_space_at(line, ifs, at))
				++at;
			if (zsh && at == n)
				fields.push_back({n, n});
		}
	}
	if (zsh && fields.empty())
		fields.push_back({n, n});
}

// What zsh gives the last name: all from `start` on, less the IFS white space
// at the end, escaped or not.
std::string_view zsh_remainder(const input_line& line, std::string_view ifs, size_t start) {
	const std::string_view text = line.text.view();
	size_t end = text.size();
	while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\n') &&
	       ifs.find(text[end - 1]) != std::string_view::npos)
		--end;
	return text.substr(start, end - start);
}

// `read`'s buffers, kept between calls so a warm `while read` loop takes no heap
// for its lines (#350 stage 6). One per nesting level: `read` runs no shell code,
// but a trap could, so a call that finds them in use takes its own.
struct read_scratch {
	input_line line;
	tl::vector<line_field> fields;
	bool busy = false;

	void release() noexcept {
		busy = false;
		if (line.text.capacity() < size_t{1} << 20) [[likely]]
			return;
		// Not a large line's storage.
		line = input_line{};
		fields = tl::vector<line_field>{};
	}
};
read_scratch& shared_read_scratch() {
	static read_scratch scratch;
	return scratch;
}

// `read`'s options. `-d` is POSIX Issue 8 and the reason read-p.tst scores 32
// rather than 31 on a shell that has it: dash predates the addition and fails
// that one case. The divergence is deliberate and recorded, per ADR-0001.
//
// The delimiter is a VIEW rather than a char, because that is what the table can
// store; `read` takes its first byte. A default of `\n` cannot live in the view -
// an absent `-d` and `-d ''` have to stay distinguishable, and the second means
// NUL - so the view starts unset and the newline is applied where it is read.
struct read_opts {
	bool raw = false;                 // -r
	std::string_view delimiter{"\n"}; // -d
	std::string_view fd;              // -u: ksh's, bash's and zsh's descriptor
	bool coprocess = false;           // -p: zsh's coprocess
	std::string_view timeout;         // -t: seconds to wait for the first byte
	bool echo_only = false;           // -e: zsh's, echo the line, assign nothing
	bool echo = false;                // -E: zsh's, echo the line and assign it
	bool array = false;               // -A: zsh's, the fields into the first name
	bool query = false;               // -q: zsh's, one character, y or n
	bool characters = false;          // -k[N]: zsh's, N characters (the count stripped first)
	bool silent = false;              // -s: zsh's and bash's, no echo on a terminal
	bool nothing = false;             // -n: zsh's completion flag, which reads as without it
	bool set_aside = false;           // -z: zsh's, the newest line of the buffer stack
};

constexpr auto kRead = args::spec<read_opts>(
	args::option{'r', args::field<&read_opts::raw>}
		.help("do not treat a backslash as an escape"),
	args::option{'d', args::field<&read_opts::delimiter>, args::value("DELIM")}
		.help("read up to DELIM's first byte rather than to a newline"),
	args::option{'u', args::field<&read_opts::fd>, args::value("FD")}
		.help("read from descriptor FD rather than standard input"),
	args::option{'p', args::field<&read_opts::coprocess>}
		.help("read from the coprocess (zsh)"),
	args::option{'t', args::field<&read_opts::timeout>, args::value("SECONDS")}
		.help("fail if no input arrives within SECONDS"),
	args::option{'e', args::field<&read_opts::echo_only>}
		.help("echo the line to standard output and assign nothing (zsh)"),
	args::option{'E', args::field<&read_opts::echo>}
		.help("echo the line to standard output as well (zsh)"),
	args::option{'A', args::field<&read_opts::array>}
		.help("assign the fields to the first name as an array (zsh)"),
	args::option{'q', args::field<&read_opts::query>}
		.help("read one character: y for y or Y, n otherwise (zsh)"),
	args::option{'k', args::field<&read_opts::characters>}
		.help("-kN: read N characters, one without N (zsh)"),
	args::option{'s', args::field<&read_opts::silent>}
		.help("do not echo what is typed at a terminal"),
	args::option{'n', args::field<&read_opts::nothing>}
		.help("no effect here (zsh)"),
	args::option{'z', args::field<&read_opts::set_aside>}
		.help("read what `print -z` or push-line set aside (zsh)"));

// zsh's `-t` takes its number only where one stands: attached, or a next word
// that begins with a digit. Otherwise it is no wait at all, and the letter is
// turned into `n`, which means nothing. Returns where, to be put back.
char* bare_read_timeout(char** argv) {
	for (size_t i = 1; argv[i] != nullptr && argv[i][0] == '-' && argv[i][1] != '\0'; ++i) {
		const std::string_view w = argv[i];
		if (w == "--")
			break;
		const size_t k = std::min(w.find_first_of("dut", 1), w.size());
		if (k + 1 < w.size() || k == w.size())
			continue;
		const char* const next = argv[i + 1];
		if (w[k] == 't' && (next == nullptr || !((*next >= '0' && *next <= '9') || *next == '.'))) {
			argv[i][k] = 'n';
			return argv[i] + k;
		}
		if (next == nullptr)
			break;
		++i;
	}
	return nullptr;
}

// What a signal that ends the shell in a `read -s` puts back first.
struct quiet_terminal {
	int fd;
	termios before;
	bool on;
};
quiet_terminal g_quiet_terminal{};

// tcgetpgrp, or a script in the background would stop at the tcsetattr. All of
// these are the lazy slots' `for_handlers`, or echo_off has called them.
extern "C" void restore_echo_and_die(int signo) {
	const int fd = g_quiet_terminal.fd;
	if (::tcgetpgrp(fd) == ::getpgrp())
		(void)::tcsetattr(fd, TCSANOW, &g_quiet_terminal.before);
	struct sigaction dfl {};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	(void)::sigaction(signo, &dfl, nullptr);
	(void)::raise(signo);  // held until the handler returns
}

// `read -s`: the terminal's echo off while it lives, and on again when a signal
// at its default action ends the shell in it, as in bash. zsh leaves it off.
class echo_off : private unwind_canary::guard {
public:
	// `by_character`: bash's `read -n`, `-N` and `-d`, which the terminal's
	// line editing would hold back until Enter.
	echo_off(shell_state& state, int fd, bool wanted, bool by_character = false) noexcept
	    : _state(state), _fd(fd) {
		if ((!wanted && !by_character) || ::tcgetattr(fd, &_before) != 0)
			return;
		// A trap's own `read -s`, inside another: the terminal goes back to what
		// the outer one found.
		_outer = g_quiet_terminal.on;
		if (!_outer) {
			g_quiet_terminal = {fd, _before, true};
			g_drop_own_handlers = give_up;
			guard();
		}
		termios quiet = _before;
		if (wanted)
			quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
		_by_character = by_character;
		if (by_character) {
			quiet.c_lflag &= ~static_cast<tcflag_t>(ICANON);
			quiet.c_cc[VMIN] = 1;
			quiet.c_cc[VTIME] = 0;
		}
		_changed = ::tcsetattr(fd, TCSADRAIN, &quiet) == 0;
		_armed = true;
	}
	~echo_off() {
		if (_changed) {
			// The line editing it took away comes back with an empty queue only: the
			// kernel may spoil what is typed ahead (#500, `ui::terminal`).
			if (_by_character && (_before.c_lflag & ICANON) != 0 && _state.keeps_line_editing_off(_fd))
				_before.c_lflag &= ~static_cast<tcflag_t>(ICANON);
			(void)::tcsetattr(_fd, TCSADRAIN, &_before);
		}
		if (!_armed || _outer)
			return;
		give_up();
	}
	echo_off(const echo_off&) = delete;
	echo_off& operator=(const echo_off&) = delete;

	// For the signals at their default action, again after a trap ran: it may
	// have put one back there.
	static void guard() noexcept {
		struct sigaction restore {};
		restore.sa_handler = restore_echo_and_die;
		sigemptyset(&restore.sa_mask);
		for (const int signo : kEnding)
			if (at_default(signo))
				(void)::sigaction(signo, &restore, nullptr);
	}

private:
	// Also for a child, which a trap in this `read` forked: its death is not the
	// end of the `read`, and the terminal is not its to set.
	static void give_up() noexcept {
		g_quiet_terminal.on = false;
		g_drop_own_handlers = nullptr;
		struct sigaction dfl {};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		// A trap that ran meanwhile may have set its own.
		for (const int signo : kEnding)
			if (handler_of(signo) == restore_echo_and_die)
				(void)::sigaction(signo, &dfl, nullptr);
	}
	static constexpr int kEnding[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};
	static void (*handler_of(int signo) noexcept)(int) {
		struct sigaction now {};
		if (::sigaction(signo, nullptr, &now) != 0 || (now.sa_flags & SA_SIGINFO) != 0)
			return SIG_IGN;
		return now.sa_handler;
	}
	static bool at_default(int signo) noexcept { return handler_of(signo) == SIG_DFL; }

	shell_state& _state;
	int _fd;
	termios _before;  // only when _changed
	bool _by_character = false;
	bool _changed = false;
	bool _armed = false;
	bool _outer = false;
};

void guard_the_echo() noexcept {
	if (g_quiet_terminal.on) [[unlikely]]
		echo_off::guard();
}

// zsh's `-kN`: the count is attached digits the option table cannot read, so
// it is taken off the word first. 0 when no option word holds a `k`. `timeout`:
// some word may hold a `-t`. `apart`: the count is this word, the one after a
// `-k` that ends its own (`-k 3`), as zsh has it.
size_t strip_character_count(char** argv, tl::small_string& kept, char*& word, bool& timeout,
                             size_t& apart) {
	for (size_t i = 1; argv[i] != nullptr && argv[i][0] == '-' && argv[i][1] != '\0'; ++i) {
		const std::string_view w = argv[i];
		if (w == "--")
			break;
		// A value-taking letter ends the word's options: `-dk` reads to `k`,
		// and `-d k` takes the next word as its value.
		size_t k = 1;
		while (k < w.size() && w[k] != 'k' && w[k] != 'd' && w[k] != 'u' && w[k] != 't')
			++k;
		timeout |= k != w.size() && (w[k] == 't' || w[k] == 'k');
		if (k == w.size() || w[k] != 'k') {
			if (k + 1 == w.size() && argv[i + 1] != nullptr)
				++i;
			continue;
		}
		const std::string_view digits = w.substr(k + 1);
		const digit_run run =
			scan_digits(digits.substr(0, std::min(digits.find_first_not_of("0123456789"), digits.size())),
			            10, 1u << 20);
		if (run.consumed == 0) {
			if (digits.empty() && argv[i + 1] != nullptr) {
				const std::string_view next = argv[i + 1];
				const digit_run count = scan_digits(next, 10, 1u << 20);
				if (count.consumed != 0 && count.consumed == next.size()) {
					apart = i + 1;
					return static_cast<size_t>(count.value);
				}
			}
			return 1;
		}
		const size_t end = k + 1 + run.consumed;
		const size_t count = static_cast<size_t>(run.value);
		kept.assign(w.substr(0, k + 1));
		kept.append(w.substr(end));
		word = argv[i];
		argv[i] = kept.data();
		return count;
	}
	return 0;
}

// `read -t`: whether `fd` has something to say in time, `byte` or `end`. A
// signal is answered as read_byte has it, and the time is not begun again; only
// zsh gives up when a trap has run, with status 1, its poll being over.
} // namespace

byte_read readable_within(shell_state& state, int fd, double seconds) {
	using namespace std::chrono;
	const auto due = tl::steady_clock::now() +
	                 milliseconds{seconds > 2e6 ? 2000000000 : static_cast<int>(seconds * 1000.0)};
	for (;;) {
		if (const wait_answer answer = answer_to_signals(state); answer != wait_answer::none)
			[[unlikely]] {
			if (const byte_read over = answer_signals(state, answer); over != byte_read::byte)
				return over;
			if (state.like_zsh())
				return byte_read::end;
		}
		interruptible_wait wait{fd};
		if (answer_to_signals(state) != wait_answer::none)
			continue;
		const auto left = ceil<milliseconds>(due - tl::steady_clock::now()).count();
		pollfd ready{fd, POLLIN, 0};
		before_blocking();
		const int got = ::poll(&ready, 1, left > 0 ? static_cast<int>(left) : 0);
		if (!wait.cut() && (got >= 0 || errno != EINTR))
			return got > 0 ? byte_read::byte : byte_read::end;
	}
}

namespace {

// One character from `fd`, whole: a lead byte's continuation bytes are read
// with it. Empty at the end of input, or what ended the wait.
byte_read read_one_character(shell_state& state, int fd, tl::string& out) {
	char c = '\0';
	if (const byte_read got = read_byte(state, fd, c); got != byte_read::byte)
		return got;
	out += c;
	const auto lead = static_cast<unsigned char>(c);
	const size_t more = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
	for (size_t i = 0; i < more; ++i) {
		if (const byte_read got = read_byte(state, fd, c); got != byte_read::byte)
			return got;
		out += c;
		if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
			break;
	}
	return byte_read::byte;
}

} // namespace

void write_to_terminal(const shell_state& state, std::string_view text) {
	int fd = state.tty_fd() >= 0 ? state.tty_fd() : STDERR_FILENO;
	int opened = -1;
	bool again = state.tty_fd() >= 0;
	std::fflush(stdout);
	std::fflush(stderr);
	while (!text.empty()) {
		const ssize_t wrote = ::write(fd, text.data(), text.size());
		if (wrote > 0) {
			text.remove_prefix(static_cast<size_t>(wrote));
			continue;
		}
		if (wrote < 0 && errno == EINTR)
			continue;
		// The descriptor is a copy of standard input, and `lesh </dev/tty` opens that for
		// reading only. Once, and for EBADF alone: a terminal that is gone stays gone.
		if (wrote == 0 || errno != EBADF || !std::exchange(again, false))
			break;
		opened = ::open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
		fd = opened >= 0 ? opened : STDERR_FILENO;
	}
	if (opened >= 0)
		(void)::close(opened);
}

rm_answer ask_rm_star(shell_state& state, std::string_view directory) {
	static constexpr auto waits = static_cast<size_t>(zsh_opt::row("rmstarwait"));
	constexpr double kWait = 10;
	constexpr int kMost = 100;
	const int fd = state.tty_fd();
	tl::string path;
	if (!directory.starts_with('/')) {
		path += state.logical_working_directory();
		if (!directory.empty() && !path.view().ends_with('/'))
			path += '/';
	}
	path += directory;
	int count = 0;
	if (DIR* const open = ::opendir(path.c_str()); open != nullptr) {
		const bool dots = state.opts().on(zsh_opt::opt::globdots);
		while (const dirent* const entry = ::readdir(open)) {
			const std::string_view name{entry->d_name};
			if (name == "." || name == ".." || (!dots && name.starts_with('.')))
				continue;
			if (++count > kMost)
				break;
		}
		(void)::closedir(open);
	}
	tl::string ask{"lesh: sure you want to delete "};
	if (count > kMost)
		ask += "more than 100 files in ";
	else if (count == 1)
		ask += "the only file in ";
	else if (count == 0)
		ask += "all the files in ";
	else
		ask.append("all ").append(tl::decimal{count}.view()).append(" files in ");
	for (const char c : path.view())  // a name is not to move the cursor
		ask += static_cast<unsigned char>(c) < 0x20 || c == 0x7f ? '?' : c;

	const echo_off quiet{state, fd, true, true};
	const auto over = [&state](byte_read what) {
		write_to_terminal(state, "\n");
		return what == byte_read::interrupted ? rm_answer::interrupted : rm_answer::no;
	};
	if (state.zsh_option_on(waits)) {
		ask += "? (waiting ten seconds)\a";
		write_to_terminal(state, ask.view());
		if (const byte_read what = readable_within(state, -1, kWait);
		    what == byte_read::interrupted || what == byte_read::left)
			return over(what);
		ask.assign("\n");
	}
	// An answer is one that was typed at the question: a `y` from before it is
	// dropped, as in zsh.
	(void)::tcflush(fd, TCIFLUSH);
	ask += " [yn]? \a";
	write_to_terminal(state, ask.view());
	for (;;) {
		tl::string key;
		const byte_read got = read_one_character(state, fd, key);
		if (got == byte_read::trapped)
			continue;
		if (got != byte_read::byte)
			return over(got);
		const char c = key.view()[0];
		const bool yes = c == 'y' || c == 'Y';
		if (yes || c == 'n' || c == 'N' || c == '\n' || c == '\r') {
			write_to_terminal(state, yes ? "y\n" : "n\n");
			return yes ? rm_answer::yes : rm_answer::no;
		}
		write_to_terminal(state, "\a");
	}
}

namespace {

// A `break` that bash holds while a `read` waits is due when the `read` is over.
struct held_flow : unwind_canary::guard {
	shell_state& state;
	~held_flow() {
		if (state.current_emulation().shell == emulation::bash)
			state.end_wait();
	}
};

// bash 5.3's `read` options.
struct bash_read_opts {
	bool raw = false;                 // -r
	bool silent = false;              // -s
	bool readline = false;            // -e, -E: the terminal's own line editing serves
	std::string_view array;           // -a
	std::string_view delimiter{"\n"}; // -d
	std::string_view initial;         // -i: readline's text to start from
	std::string_view up_to;           // -n
	std::string_view exactly;         // -N
	std::string_view prompt;          // -p
	std::string_view timeout;         // -t
	std::string_view fd;              // -u
};
constexpr auto kBashRead = args::spec<bash_read_opts>(
	args::option{'a', args::field<&bash_read_opts::array>, args::value("ARRAY")}
		.help("assign the words to ARRAY's elements"),
	args::option{'d', args::field<&bash_read_opts::delimiter>, args::value("DELIM")}
		.help("read up to DELIM's first byte rather than to a newline"),
	args::option{'e', args::field<&bash_read_opts::readline>}
		.help("no effect: the terminal edits the line"),
	args::option{'E', args::field<&bash_read_opts::readline>}
		.help("no effect: the terminal edits the line"),
	args::option{'i', args::field<&bash_read_opts::initial>, args::value("TEXT")}
		.help("no effect: the text is not offered for editing"),
	args::option{'n', args::field<&bash_read_opts::up_to>, args::value("COUNT")}
		.help("read COUNT characters at most, or up to the delimiter"),
	args::option{'N', args::field<&bash_read_opts::exactly>, args::value("COUNT")}
		.help("read exactly COUNT characters, delimiters included, and do not split"),
	args::option{'p', args::field<&bash_read_opts::prompt>, args::value("PROMPT")}
		.help("write PROMPT to standard error first, when reading from a terminal"),
	args::option{'r', args::field<&bash_read_opts::raw>}
		.help("do not treat a backslash as an escape"),
	args::option{'s', args::field<&bash_read_opts::silent>}
		.help("do not echo what is typed at a terminal"),
	args::option{'t', args::field<&bash_read_opts::timeout>, args::value("SECONDS")}
		.help("give up after SECONDS, with a status above 128"),
	args::option{'u', args::field<&bash_read_opts::fd>, args::value("FD")}
		.help("read from descriptor FD rather than standard input"));

// The count of an option that takes one, or -1.
int64_t count_of(std::string_view text) {
	const numeric_result n = parse_integer(text, numeric_site::print_descriptor);
	return n.status == numeric_parse::ok ? n.value : -1;
}

// `-u FD`, as bash's `read` and `mapfile` check it; -1 when refused.
int descriptor_of(const char* who, std::string_view text) {
	const int64_t fd = count_of(text);
	if (fd < 0) {
		report("%s: %.*s: invalid file descriptor specification", who,
		       static_cast<int>(text.size()), text.data());
		return -1;
	}
	if (::fcntl(static_cast<int>(fd), F_GETFD) < 0) {
		report("%s: %lld: invalid file descriptor: %s", who, static_cast<long long>(fd),
		       std::strerror(errno));
		return -1;
	}
	return static_cast<int>(fd);
}

// bash's reading by the character or against the clock: `limit` characters at
// most when it is not negative, a backslash's pair one of them; `whole` reads
// through the delimiter; `due` is when to give up, or null. True when it did.
bool read_characters(shell_state& state, int fd, char delimiter, bool raw, int64_t limit,
                     bool whole, const tl::steady_clock::time_point* due, input_line& line) {
	line.text.clear();
	line.escaped.clear();
	line.at_eof = false;
	line.over = byte_read::byte;
	size_t more = 0;  // continuation bytes the last character is owed
	const auto next = [&](char& c) {
		if (due != nullptr) {
			const std::chrono::duration<double> left = *due - tl::steady_clock::now();
			if (const byte_read ready = readable_within(state, fd, std::max(left.count(), 0.0));
			    ready != byte_read::byte) {
				line.over = ready;
				return false;
			}
		}
		if (const byte_read got = read_byte(state, fd, c); got != byte_read::byte) {
			line.at_eof = true;
			line.over = got;
			return false;
		}
		return true;
	};
	for (int64_t count = 0; limit < 0 || count < limit || more > 0;) {
		char c = '\0';
		if (!next(c))
			return !line.at_eof && line.over == byte_read::end;
		if (!whole && c == delimiter)
			break;
		bool escaped = false;
		if (!raw && c == '\\') {
			if (!next(c))
				return !line.at_eof && line.over == byte_read::end;
			if (c == '\n')
				continue;
			escaped = true;
		}
		if (c == '\0')
			continue;
		line.text += c;
		line.escaped += escaped ? '\1' : '\0';
		const auto byte = static_cast<unsigned char>(c);
		if ((byte & 0xC0) == 0x80 && more > 0) {
			--more;
			continue;
		}
		more = byte >= 0xF0 ? 3 : byte >= 0xE0 ? 2 : byte >= 0xC0 ? 1 : 0;
		++count;
	}
	return false;
}

builtin_result bash_read(shell_state& state, char** argv, bool own_input) {
	const auto parsed = args::parse(kBashRead, argv);
	if (parsed.err)
		return {report_option_error("read", parsed.err)};
	const bash_read_opts& o = parsed.opts;
	char** const names = parsed.rest;
	const auto refuse = [](std::string_view what, const char* why) {
		report("read: %.*s: %s", static_cast<int>(what.size()), what.data(), why);
		return builtin_result{1};
	};
	int64_t limit = -1;
	const bool whole = o.exactly.data() != nullptr;
	if (const std::string_view count = whole ? o.exactly : o.up_to; count.data() != nullptr)
		if ((limit = count_of(count)) < 0)
			return refuse(count, "invalid number");
	double seconds = -1;
	if (o.timeout.data() != nullptr) {
		char* end = nullptr;
		const tl::small_string text{o.timeout};
		seconds = std::strtod(text.c_str(), &end);
		if (end == text.c_str() || *end != '\0' || seconds < 0)
			return refuse(o.timeout, "invalid timeout specification");
	}
	int fd = STDIN_FILENO;
	if (o.fd.data() != nullptr && (fd = descriptor_of("read", o.fd)) < 0)
		return {1};
	if (o.array.data() != nullptr) {
		if (!shell_name::is(o.array))
			return refuse_name(state, "read", o.array);
		if (state.is_hash(o.array))
			return refuse(o.array, "not an indexed array");
	}
	const held_flow held{{}, state};
	const stage_terminal terminal{state, fd};
	if (seconds == 0) {  // only asks
		const byte_read ready = readable_within(state, fd, 0);
		return {ready == byte_read::byte ? 0 : 1};
	}
	const char delimiter = o.delimiter.empty() ? '\0' : o.delimiter[0];
	const echo_off quiet{state, fd, o.silent, limit >= 0 || delimiter != '\n'};
	if (!o.prompt.empty() && ::isatty(fd) != 0) {
		std::fflush(stdout);
		(void)::write(STDERR_FILENO, o.prompt.data(), o.prompt.size());
	}

	read_scratch* scratch = &shared_read_scratch();
	read_scratch own;
	if (scratch->busy)
		scratch = &own;
	scratch->busy = true;
	struct release_scratch : unwind_canary::guard {
		read_scratch* held;
		~release_scratch() { held->release(); }
	} const release{{}, scratch};
	const tl::small_string ifs{state.ifs()};  // from before the wait; see builtin_read
	input_line& line = scratch->line;
	bool gave_up = false;
	if (limit < 0 && seconds < 0) [[likely]] {
		read_input_line(state, fd, own_input, {&delimiter, 1}, o.raw, false, line);
		drop_nuls(line);
	} else {
		tl::steady_clock::time_point due{};
		if (seconds > 0)
			due = tl::steady_clock::now() + std::chrono::milliseconds{
				seconds > 2e6 ? 2000000000 : static_cast<int64_t>(seconds * 1000.0)};
		gave_up = read_characters(state, fd, delimiter, o.raw, limit, whole,
		                          seconds > 0 ? &due : nullptr, line);
	}
	if (line.over == byte_read::interrupted) [[unlikely]]
		return {128 + SIGINT};
	if (line.over == byte_read::left) [[unlikely]]
		return {state.last_status()};
	// An error, a directory's say, ends the input as the end of a file does; a
	// read of nothing tells the two apart.
	if (char none = '\0'; line.at_eof && ::read(fd, &none, 0) < 0) [[unlikely]]
		report("read: %d: read error: %s", fd, std::strerror(errno));
	const int status = gave_up ? 128 + SIGALRM : line.at_eof ? 1 : 0;

	const std::string_view text = line.text.view();
	if (o.array.data() != nullptr) {
		tl::vector<std::string_view> elements;
		if (whole) {
			elements.push_back(text);
		} else {
			split_line(line, ifs, false, scratch->fields);
			for (const line_field& f : scratch->fields)
				elements.push_back(text.substr(f.start, f.end - f.start));
		}
		if (!state.set_array(o.array, {elements.data(), elements.size()})) {
			shell_state::report_readonly({}, o.array);
			return {1};
		}
		return {status};
	}
	if (names[0] == nullptr)
		return {assign_reference(state, "read", "REPLY", text) != 0 ? 1 : status};
	const tl::vector<line_field>& fields = scratch->fields;
	if (whole) {
		scratch->fields.clear();
		scratch->fields.push_back({0, text.size()});
	} else {
		split_line(line, ifs, false, scratch->fields);
	}
	for (size_t v = 0; names[v] != nullptr; ++v) {
		std::string_view value;
		if (names[v + 1] == nullptr && fields.size() > v + 1) {
			// The last name takes what is left, less the IFS white space at its end.
			size_t end = text.size();
			while (end > fields[v].start && is_ifs_space_at(line, ifs, end - 1))
				--end;
			value = text.substr(fields[v].start, end - fields[v].start);
		} else if (v < fields.size()) {
			value = text.substr(fields[v].start, fields[v].end - fields[v].start);
		}
		if (assign_reference(state, "read", names[v], value) != 0)
			return {1};
	}
	return {status};
}

struct mapfile_opts {
	std::string_view delimiter{"\n"}; // -d
	std::string_view count;           // -n: 0 is all
	std::string_view origin;          // -O
	std::string_view skip;            // -s
	bool trim = false;                // -t
	std::string_view fd;              // -u
	std::string_view callback;        // -C
	std::string_view quantum;         // -c
};
constexpr auto kMapfile = args::spec<mapfile_opts>(
	args::option{'d', args::field<&mapfile_opts::delimiter>, args::value("DELIM")}
		.help("a line ends at DELIM's first byte rather than at a newline"),
	args::option{'n', args::field<&mapfile_opts::count>, args::value("COUNT")}
		.help("read COUNT lines at most; 0 reads all"),
	args::option{'O', args::field<&mapfile_opts::origin>, args::value("ORIGIN")}
		.help("assign from index ORIGIN on and keep the other elements"),
	args::option{'s', args::field<&mapfile_opts::skip>, args::value("COUNT")}
		.help("drop the first COUNT lines"),
	args::option{'t', args::field<&mapfile_opts::trim>}
		.help("remove the delimiter from each line"),
	args::option{'u', args::field<&mapfile_opts::fd>, args::value("FD")}
		.help("read from descriptor FD rather than standard input"),
	args::option{'C', args::field<&mapfile_opts::callback>, args::value("CALLBACK")}
		.help("run CALLBACK with the index and the line before each QUANTUM-th line is assigned"),
	args::option{'c', args::field<&mapfile_opts::quantum>, args::value("QUANTUM")}
		.help("how many lines pass between two calls of CALLBACK, 5000 unless given"));

builtin_result builtin_read(shell_state& state, char** argv) {
	const bool own_input = state.take_private_input();
	if (state.current_emulation().shell == emulation::bash)
		return bash_read(state, argv, own_input);
	// POSIX: reads ONE line, splits it on IFS, and assigns to the named variables
	// with the LAST one receiving everything that remains - which is what makes
	// `read first rest` work.
	tl::small_string stripped;
	char* stripped_word = nullptr;
	bool timeout_word = false;
	size_t apart = 0;
	const size_t character_count =
		strip_character_count(argv, stripped, stripped_word, timeout_word, apart);
	const bool like_zsh = state.like_zsh();
	char* const timeout_letter = like_zsh && timeout_word ? bare_read_timeout(argv) : nullptr;
	// `-k 3`: the count stands before the options while they are parsed.
	if (apart != 0) [[unlikely]]
		std::rotate(argv + 1, argv + apart, argv + apart + 1);
	auto parsed = args::parse(kRead, apart != 0 ? argv + 1 : argv, like_zsh);
	if (apart != 0) [[unlikely]]
		std::rotate(argv + 1, argv + 2, argv + apart + 1);
	if (timeout_letter != nullptr) [[unlikely]]
		*timeout_letter = 't';
	if (stripped_word != nullptr) [[unlikely]] {
		for (size_t i = 1; argv[i] != nullptr; ++i)
			if (argv[i] == stripped.data())
				argv[i] = stripped_word;
	}
	if (parsed.err)
		return {report_option_error(argv[0], parsed.err)};
	if (((parsed.opts.nothing || parsed.opts.set_aside) && !like_zsh) ||
	    (parsed.opts.silent && state.current_emulation().shell == emulation::sh)) [[unlikely]] {
		return {report_option_error("read", args::error{args::error_kind::unknown_option,
		                                                parsed.opts.nothing     ? 'n'
		                                                : parsed.opts.set_aside ? 'z' : 's'})};
	}
	if (argv[0][0] == 'g') [[unlikely]]  // `getln` is `read -zr`
		parsed.opts.set_aside = parsed.opts.raw = true;
	const bool raw = parsed.opts.raw;
	// The delimiter is the rest of the word (`-d:`) or the next one (`-d :`) - the
	// table takes both, as XBD 12.2 Guideline 7 requires and as this loop already
	// did. An EMPTY one means NUL, as it does in bash. Its first CHARACTER, which
	// zsh's `-d £` makes several bytes.
	const std::string_view given = parsed.opts.delimiter;
	const std::string_view delimiter =
		given.empty() ? std::string_view{"\0", 1}
		              : given.substr(0, static_cast<unsigned char>(given.front()) < 0x80
		                                    ? 1
		                                    : grapheme::character_length(given, 0));
	size_t first = static_cast<size_t>(parsed.rest - argv);
	int fd = STDIN_FILENO;
	if (!parsed.opts.fd.empty()) [[unlikely]] {
		const numeric_result n = parse_integer(parsed.opts.fd, numeric_site::print_descriptor);
		if (n.status != numeric_parse::ok && like_zsh) {
			const int width = static_cast<int>(parsed.opts.fd.size());
			if (parsed.opts.fd[0] != '-')
				report_zsh("read", "number expected after -u: %.*s", width, parsed.opts.fd.data());
			return {1};
		}
		if (n.status != numeric_parse::ok) {
			report("read: %.*s: invalid file descriptor specification",
			       static_cast<int>(parsed.opts.fd.size()), parsed.opts.fd.data());
			return {1};
		}
		fd = static_cast<int>(n.value);
	}
	if (parsed.opts.coprocess) [[unlikely]] {
		fd = state.coprocess().read;
		if (fd < 0) {
			report("read: -p: no coprocess");
			return {1};
		}
	}
	const held_flow held{{}, state};
	// `-q` and `-k` get a character as it is typed. In a widget the line stays on
	// the screen while they wait, and the key is not echoed over it.
	const bool by_character = parsed.opts.query || parsed.opts.characters;
	bool unseen = parsed.opts.silent;
	tl::string got;
	size_t read = 0;
	const size_t want = parsed.opts.query || character_count == 0 ? 1 : character_count;
	if (by_character && parsed.opts.fd.empty()) [[unlikely]]
		if (editor_console* const editor = state.editor(); editor != nullptr && editor->editing()) {
			while (read < want && editor->next_typed(got))
				++read;
			if (editor->scope != nullptr)
				editor->scope->count_pending();
			if (read < want)
				editor->redisplay();
			// The terminal, whatever the function's standard input is.
			if (state.tty_fd() >= 0)
				fd = state.tty_fd();
			unseen = true;
		}
	// So is what `-d` waits for, which the terminal would hold back until Enter.
	const bool own_end = delimiter.front() != '\n';
	const stage_terminal terminal{state, fd};
	const echo_off quiet{state, fd, unseen, by_character || own_end};
	// `-t SECONDS`: nothing arriving in time fails with nothing assigned.
	if (!parsed.opts.timeout.empty() && read == 0) [[unlikely]] {
		char* end = nullptr;
		const tl::small_string text{parsed.opts.timeout};
		const double seconds = std::strtod(text.c_str(), &end);
		if (end == text.c_str() || *end != '\0' || seconds < 0) {
			report("read: %.*s: invalid timeout specification",
			       static_cast<int>(parsed.opts.timeout.size()), parsed.opts.timeout.data());
			return {1};
		}
		const byte_read arrived = readable_within(state, fd, seconds);
		if (arrived == byte_read::left)
			return {state.last_status()};
		if (arrived != byte_read::byte)
			return {1};
	}
	// zsh's and ksh's `name?prompt`: the prompt goes to a terminal's reader.
	std::string_view first_name = argv[first] != nullptr ? argv[first] : "";
	size_t mark = like_zsh ? 0 : first_name.size();
	while (mark < first_name.size() && first_name[mark] != '?')
		++mark;
	if (mark != first_name.size()) [[unlikely]] {
		if (::isatty(fd) != 0) {
			std::fflush(stdout);
			(void)::write(STDERR_FILENO, first_name.data() + mark + 1, first_name.size() - mark - 1);
		}
		first_name = mark == 0 ? std::string_view{"REPLY"} : first_name.substr(0, mark);
	}
	if (like_zsh && parsed.opts.array && argv[first] != nullptr && argv[first + 1] != nullptr)
		[[unlikely]] {
		report_zsh("read", "only one array argument allowed");
		return {1};
	}

	// zsh's `-e` and `-E`.
	const bool echo_line = parsed.opts.echo || parsed.opts.echo_only;
	const bool assign_none = parsed.opts.echo_only;

	// zsh's `-q` and `-kN`: characters, not a line, and no splitting.
	if (by_character) [[unlikely]] {
		for (; read < want; ++read) {
			const size_t before = got.size();
			const byte_read ended = read_one_character(state, fd, got);
			if (ended == byte_read::left) [[unlikely]]
				return {state.last_status()};
			if (got.size() == before)
				break;
		}
		const std::string_view target =
			first_name.empty() ? std::string_view{"REPLY"} : first_name;
		const bool yes = got.view() == "y" || got.view() == "Y";
		const std::string_view value = !parsed.opts.query ? got.view() : yes ? "y" : "n";
		note_value(value);
		if (like_zsh && !shell_name::is(target))
			return give_scalar(state, target, value,
			                   parsed.opts.query ? (yes ? 0 : 1) : (read == want ? 0 : 1));
		if (!state.set(target, value)) {
			shell_state::report_readonly("read", target);
			return {2};
		}
		return {parsed.opts.query ? (yes ? 0 : 1) : (read == want ? 0 : 1)};
	}

	read_scratch* scratch = &shared_read_scratch();
	read_scratch own;
	if (scratch->busy)
		scratch = &own;
	scratch->busy = true;
	struct release_scratch : unwind_canary::guard {
		read_scratch* held;
		~release_scratch() { held->release(); }
	} const release{{}, scratch};
	// An IFS with a backslash splits at it, so nothing is escaped (zsh).
	const bool escapes =
		!raw && !(like_zsh && state.ifs().find('\\') != std::string_view::npos);
	// A COPY, and from before the wait: IFS may be one of the targets (#271 B-1),
	// and a trap may assign it, but the line is split by what `read` began with.
	// Three bytes by default, so the small-string buffer holds it.
	const tl::small_string ifs{state.ifs()};
	if (parsed.opts.set_aside) [[unlikely]]
		read_set_aside(state, !escapes, scratch->line);
	else
		read_input_line(state, fd, own_input, delimiter, !escapes, like_zsh, scratch->line);
	if (!like_zsh)
		drop_nuls(scratch->line);
	const input_line& line = scratch->line;
	note_value(line.text);
	// INTERRUPTED: nothing assigned, 130, and the SIGINT left pending for the
	// boundary, which abandons the rest of the line (#242). bash leaves the
	// variables as they were too; zsh empties them. LEFT by a trap: its status.
	if (line.over == byte_read::interrupted) [[unlikely]]
		return {128 + SIGINT};
	if (line.over == byte_read::left) [[unlikely]]
		return {state.last_status()};

	// A readonly target makes `read` FAIL rather than discard the line quietly.
	// dash reports `read: v: is read only` and returns 2 and, being a regular
	// builtin, carries on.
	const auto assign = [&state](std::string_view name, std::string_view value) {
		if (state.set(name, value))
			return true;
		shell_state::report_readonly("read", name);
		return false;
	};

	// EOF reached before the delimiter fails, but the variables are still assigned:
	// `read a </dev/null` leaves `a` set to the empty string with status 1, and
	// `printf 'foo bar' | read a b` assigns both. dash agrees, and read-p.tst
	// asserts both ("EOF fails read", "variables are assigned even if EOF is
	// reached without newline"). Returning early on EOF is what left every variable
	// UNSET.
	const int status = line.at_eof ? 1 : 0;
	if (echo_line && !like_zsh) [[unlikely]] {
		std::fwrite(line.text.data(), 1, line.text.size(), stdout);
		std::fputc('\n', stdout);
		std::fflush(stdout);
		if (assign_none)
			return {status};
	}

	// No operands: bash, ksh and zsh assign REPLY; dash makes it an error. Kept
	// because no conformance assertion covers it and `while read; do` is common.
	// zsh's is trimmed as one name's value is.
	const auto echo_value = [echo_line, like_zsh](std::string_view value) {
		if (!echo_line || !like_zsh) [[likely]]
			return;
		std::fwrite(value.data(), 1, value.size(), stdout);
		std::fputc('\n', stdout);
	};
	if (argv[first] == nullptr && !parsed.opts.array) {
		if (!like_zsh)
			return {assign("REPLY", line.text) ? status : 2};
		size_t start = 0;
		while (start < line.text.size() && is_ifs_space_at(line, ifs, start))
			++start;
		const std::string_view value = zsh_remainder(line, ifs, start);
		echo_value(value);
		return {assign_none || assign("REPLY", value) ? status : 2};
	}

	split_line(line, ifs, like_zsh, scratch->fields);
	const tl::vector<line_field>& fields = scratch->fields;
	const size_t names = argc_of(argv) - first;

	// zsh's `-A name`: every field an element.
	if (parsed.opts.array) [[unlikely]] {
		tl::vector<std::string_view> elements;
		elements.reserve(fields.size());
		for (const line_field& f : fields)
			elements.push_back(std::string_view{line.text}.substr(f.start, f.end - f.start));
		if (echo_line) {
			for (const std::string_view element : elements)
				echo_value(element);
			if (assign_none)
				return {status};
		}
		const std::string_view target = first_name.empty() ? std::string_view{"reply"} : first_name;
		if (like_zsh)
			return give_array(state, target,
			                  std::span<const std::string_view>{elements.data(), elements.size()},
			                  status);
		if (!state.set_array(target, std::span<const std::string_view>{elements.data(), elements.size()})) {
			shell_state::report_readonly("read", target);
			return {2};
		}
		return {status};
	}

	for (size_t v = 0; v < names; ++v) {
		std::string_view value;
		if (v + 1 == names && like_zsh) {
			if (v < fields.size())
				value = zsh_remainder(line, ifs, fields[v].start);
		} else if (v + 1 == names && fields.size() > names) {
			// The last variable takes the raw REMAINDER of the line, delimiters and
			// all, with trailing IFS white space removed - which is why a joined value
			// keeps a trailing `-` but not a trailing space. Trailing white space that
			// was escaped stays: it was quoted, so it is not a delimiter.
			size_t end = line.text.size();
			while (end > fields[v].start && is_ifs_space_at(line, ifs, end - 1))
				--end;
			value = std::string_view{line.text}.substr(fields[v].start, end - fields[v].start);
		} else if (v < fields.size()) {
			value = std::string_view{line.text}.substr(fields[v].start,
			                                           fields[v].end - fields[v].start);
		}
		// A name the shell could never assign is refused rather than stored under a
		// key no expansion can reach. Checked HERE rather than before the read,
		// because dash consumes the line first and then fails on the operand:
		// `printf 'A\nB\n' | { read 1bad; read x; }` leaves x as B, and the earlier
		// names are assigned before the bad one stops it.
		const std::string_view name = v == 0 ? first_name : std::string_view{argv[first + v]};
		echo_value(value);
		if (assign_none && like_zsh) [[unlikely]]
			continue;
		if (!shell_name::is(name)) {
			if (!like_zsh)
				return refuse_name(state, "read", name);
			// zsh's `read 2`, `read 'a[3]'` and `read 'h[key]'`.
			if (const builtin_result given = give_scalar(state, name, value); given.status != 0)
				return given;
			continue;
		}
		// Fewer fields than variables: the surplus variables are assigned the empty
		// string rather than left alone.
		if (!assign(name, value))
			return {2};
	}
	return {status};
}

} // namespace

int assign_reference(shell_state& state, std::string_view who, std::string_view target,
                     std::string_view value) {
	const size_t bracket = target.find('[');
	const std::string_view name = target.substr(0, bracket);
	bool ok = false;
	if (bracket == std::string_view::npos) {
		if (!shell_name::is(name))
			return refuse_name(state, who, target).status;
		ok = state.set(name, value);
	} else {
		if (!shell_name::is(name) || !target.ends_with(']') || target.size() == bracket + 2)
			return refuse_name(state, who, target).status;
		const std::string_view subscript =
			target.substr(bracket + 1, target.size() - bracket - 2);
		const tl::string expanded = state.subscript_text(subscript);
		if (state.is_hash(name)) {
			ok = state.set_key(name, expanded.view(), value);
		} else {
			const arithmetic_result r = evaluate(expanded.view(), state);
			if (!r.ok) {
				report("%.*s: %s", static_cast<int>(subscript.size()), subscript.data(),
				       r.error != nullptr ? r.error : "bad array subscript");
				return 1;
			}
			ok = state.set_element(name, zsh_opt::subscript_index(r.value, true), value);
		}
	}
	if (ok)
		return 0;
	shell_state::report_readonly({}, name);
	return 1;
}

int run_mapfile(shell_state& state, char** argv, int (*run)(void*, std::string_view), void* ctx) {
	const char* const who = argv[0];
	const auto parsed = args::parse(kMapfile, argv);
	if (parsed.err)
		return report_option_error(who, parsed.err);
	const mapfile_opts& o = parsed.opts;
	const auto refuse = [who](std::string_view what, const char* why) {
		report("%s: %.*s: %s", who, static_cast<int>(what.size()), what.data(), why);
		return 1;
	};
	const auto number = [](std::string_view text, int64_t otherwise) {
		return text.data() == nullptr ? otherwise : count_of(text);
	};
	const int64_t count = number(o.count, 0);
	const int64_t skip = number(o.skip, 0);
	const int64_t origin = number(o.origin, 0);
	const int64_t quantum = number(o.quantum, 5000);
	if (count < 0)
		return refuse(o.count, "invalid line count");
	if (skip < 0)
		return refuse(o.skip, "invalid line count");
	// bash's Arrays have gaps, so an origin there costs nothing (#349).
	const bool gaps = state.opts().on(zsh_opt::opt::basharrays);
	if (origin < 0 || (!gaps && origin > (int64_t{1} << 24)))
		return refuse(o.origin, "invalid array origin");
	if (quantum <= 0)
		return refuse(o.quantum, "invalid callback quantum");
	int fd = STDIN_FILENO;
	if (o.fd.data() != nullptr && (fd = descriptor_of(who, o.fd)) < 0)
		return 1;
	const std::string_view name =
		parsed.rest[0] != nullptr ? std::string_view{parsed.rest[0]} : std::string_view{"MAPFILE"};
	if (name.empty()) {
		report("%s: empty array variable name", who);
		return 2;
	}
	if (!shell_name::is(name))
		return refuse_name(state, who, name).status;
	if (state.is_hash(name))
		return refuse(name, "not an indexed array");
	if (state.is_readonly(name)) {
		shell_state::report_readonly({}, name);
		return 1;
	}

	const held_flow held{{}, state};
	const char delimiter = o.delimiter.empty() ? '\0' : o.delimiter[0];
	// With `-O` the elements there are stay; without it the array starts empty.
	tl::vector<char> bytes;
	tl::vector<uint32_t> ends;
	parameter_value old;
	const bool keeps = o.origin.data() != nullptr && state.lookup_value(name, old);
	const auto add = [&](std::string_view element) {
		bytes.insert(bytes.end(), element.data(), element.data() + element.size());
		ends.push_back(static_cast<uint32_t>(bytes.size()));
	};
	// Each line assigned as it is read: where a callback sees the lines before
	// its own, and where the lines go in among the elements there are.
	const bool calls = o.callback.data() != nullptr;
	const bool direct = calls || (gaps && o.origin.data() != nullptr);
	for (int64_t i = 0; !direct && i < origin; ++i)
		add(!keeps ? std::string_view{}
		    : old.is_array
		        ? i < old.elements.count ? old.elements[static_cast<uint32_t>(i)] : std::string_view{}
		        : i == 0 ? old.scalar : std::string_view{});

	if (direct)
		(void)(keeps && gaps ? state.append_array(name, {}) : keeps || state.set_array(name, {}));

	// EVERYTHING IS TAKEN in blocks when everything is wanted; with `-n` what
	// follows the last line belongs to the next reader, so it is a byte at a time.
	char block[4096];
	size_t have = 0, used = 0;
	bool ended = false;
	int status = 0;
	const auto next = [&](char& c) {
		if (count != 0) {
			const byte_read got = read_byte(state, fd, c);
			if (got == byte_read::left)
				status = state.last_status();
			else if (got == byte_read::interrupted)
				status = 128 + SIGINT;
			return got == byte_read::byte;
		}
		if (used == have) {
			char first = '\0';
			// The first byte of a block through read_byte, for the signals.
			const byte_read got = read_byte(state, fd, first);
			if (got != byte_read::byte) {
				status = got == byte_read::left ? state.last_status()
				         : got == byte_read::interrupted ? 128 + SIGINT : 0;
				return false;
			}
			block[0] = first;
			const ssize_t n = [&] {
				pollfd ready{fd, POLLIN, 0};
				return ::poll(&ready, 1, 0) > 0 ? ::read(fd, block + 1, sizeof block - 1) : 0;
			}();
			have = n > 0 ? static_cast<size_t>(n) + 1 : 1;
			used = 0;
		}
		c = block[used++];
		return true;
	};
	tl::string line;
	int64_t index = origin;
	for (int64_t seen = 0; !ended && (count == 0 || seen < skip + count); ++seen) {
		line.clear();
		bool any = false;
		for (;;) {
			char c = '\0';
			if (!next(c)) {
				ended = true;
				break;
			}
			any = true;
			if (c == delimiter) {
				if (!o.trim && c != '\0')
					line.push_back(c);
				break;
			}
			// A line with a NUL ends there, as bash's does.
			line.push_back(c);
		}
		if (!any || status != 0)
			break;
		if (seen < skip)
			continue;
		const std::string_view text = line.view().substr(0, line.view().find('\0'));
		if (calls && (index - origin + 1) % quantum == 0) {
			tl::string call{o.callback};
			call += ' ';
			call += tl::decimal{index};
			call += " '";
			for (const char c : text) {
				if (c == '\'')
					call += "'\\''";
				else
					call.push_back(c);
			}
			call += '\'';
			(void)run(ctx, call.view());
		}
		if (direct)
			(void)state.set_element(name, zsh_opt::subscript_index(index, true), text);
		else
			add(text);
		++index;
	}
	if (status != 0 || direct)
		return status;
	if (keeps && state.lookup_value(name, old) && old.is_array)
		for (auto i = static_cast<uint32_t>(ends.size()); i < old.elements.count; ++i)
			add(old.elements[i]);
	tl::vector<std::string_view> elements;
	elements.reserve(ends.size());
	for (size_t i = 0; i < ends.size(); ++i) {
		const uint32_t from = i == 0 ? 0 : ends[i - 1];
		elements.push_back({bytes.data() + from, ends[i] - from});
	}
	if (state.set_array(name, {elements.data(), elements.size()}))
		return 0;
	shell_state::report_readonly({}, name);
	return 1;
}

namespace {

// The arguments getopts parses: the `arg...` operands when given, and the
// positional parameters otherwise.
//
// INDEXED, NOT COLLECTED (#350 stage 3): each call reads the one or two words it
// needs, so a `while getopts` loop over n arguments is O(n) where building a
// list of all of them on every call made it O(n^2). Views, not copies: nothing
// here assigns to the positional parameters, and `state.set()` on OPTIND or
// OPTARG cannot move them - they are not variables.
class getopts_arguments {
public:
	getopts_arguments(const shell_state& state, char** argv) : _state(state) {
		if (argv[3] != nullptr) {
			_operands = argv + 3;
			while (_operands[_count] != nullptr)
				++_count;
		} else {
			_count = state.positional_count();
		}
	}
	[[nodiscard]] size_t size() const noexcept { return _count; }
	// 0-based, as the vector this replaced was.
	[[nodiscard]] std::string_view operator[](size_t at) const noexcept {
		if (_operands != nullptr)
			return _operands[at];
		std::string_view value;
		std::ignore = _state.positional_at(at + 1, value);
		return value;
	}

private:
	const shell_state& _state;
	char** _operands = nullptr;
	size_t _count = 0;
};

// One option per call, with the state split between the OPTIND variable and the
// within-word offset beside it (shell_state::getopts_offset).
//
// The invariant, and the whole design in one line: OPTIND is the index of the
// argument still to be processed, and the offset is how far into THAT argument the
// last call got. A word with letters left is still the next word, so OPTIND stays
// 1 for all of `-abc` and only becomes 2 when `c` is taken. bash, ksh and zsh all
// report it that way; dash advances OPTIND as soon as it enters the word, which
// makes `shift $((OPTIND-1))` after a mid-word `?` discard letters nobody looked
// at. Recorded as a divergence in tests/spec/posix_gaps.spec.
// `refused` is set when a write was rejected because the variable is readonly.
// getopts writes THREE variables - OPTIND, OPTARG and the name operand - and POSIX
// XBD 8.1 lets the builtin fail rather than ignore the readonlyness. dash fails,
// and getopts-p.tst's 'readonly OPTIND' and 'readonly OPTARG' each require a
// diagnostic and a non-zero status from one of the two builtins involved.
constexpr int kGetoptsAborts = -1;  // a name zsh's error abort refused

int getopts_step(shell_state& state, char** argv, bool& refused) {
	const auto write = [&state, &refused](std::string_view name, std::string_view value) {
		const bool named = shell_name::is(name);
		if (!named && state.like_zsh()) {
			refused = give_scalar(state, name, value).status != 0 || refused;
			return;
		}
		if (!named || !(name == "OPTARG" ? state.set_for_getopts(name, value)
		                                 : state.set(name, value))) {
			if (named)
				shell_state::report_readonly("getopts", name);
			else
				report("getopts: `%.*s': not a valid identifier", static_cast<int>(name.size()),
				       name.data());
			refused = true;
		}
	};
	const auto write_optind = [&state, &refused](size_t index, size_t offset) {
		if (!state.set_optind(index, offset)) {
			shell_state::report_readonly("getopts", "OPTIND");
			refused = true;
		}
	};
	const auto erase = [&state, &refused](std::string_view name) {
		if (!state.unset(name)) {
			shell_state::report_readonly("getopts", name);
			refused = true;
		}
	};

	if (argv[1] == nullptr || argv[2] == nullptr) {
		if (zsh_refuses_count(state, "getopts", argv + 1, 2, SIZE_MAX))
			return 1;
		report("getopts: usage: getopts optstring name [arg...]");
		return 2;
	}
	const std::string_view name{argv[2]};
	if (!shell_name::is(name) && !(state.like_zsh() && is_parameter_place(name))) {
		if (state.like_zsh()) {
			// zsh minds the name when it has an option to put there.
			const getopts_arguments args{state, argv};
			size_t at = 1;
			if (std::string_view text; state.lookup("OPTIND", text))
				if (const numeric_result n = parse_integer(text, numeric_site::optind);
				    n.status != numeric_parse::not_a_number && n.value > 0)
					at = static_cast<size_t>(n.value);
			if (at > args.size())
				return 1;
			const std::string_view word = args[at - 1];
			if (word.size() < 2 || (word[0] != '-' && word[0] != '+') || word == "--")
				return 1;
			report_zsh({}, "not an identifier: %.*s", static_cast<int>(name.size()), name.data());
			return kGetoptsAborts;
		}
		// bash reads the option and minds the name when it writes it.
		if (state.current_emulation().shell != emulation::bash) {
			report("getopts: %.*s: bad variable name",
			       static_cast<int>(name.size()), name.data());
			return 2;
		}
	}

	// A leading colon in optstring hands the diagnostics to the CALLER: nothing is
	// printed, and OPTARG carries the offending letter so the script can report it
	// itself. Everything below reads `quiet` rather than re-testing optstring[0],
	// because the two error paths have to agree - getopts-p.tst checks the printing
	// and the not-printing of both.
	const std::string_view optstring{argv[1]};
	const bool quiet = !optstring.empty() && optstring[0] == ':';
	const std::string_view letters = quiet ? optstring.substr(1) : optstring;

	const getopts_arguments args{state, argv};
	// zsh's `+x` options, which it takes even under POSIX_BUILTINS: the name
	// gets `+x` rather than `x`. Not dash's or bash's, whose getopts stops at a
	// `+` word as POSIX has it, so not under the sh or the bash preset.
	const emulation shell = state.current_emulation().shell;
	const bool plus_options = shell != emulation::sh && shell != emulation::bash;
	const bool zsh_words = state.opts().on(zsh_opt::opt::zshdiagnostics);

	// OPTIND is read back from the variable on every call. That is the point of
	// keeping it there: a caller's `OPTIND=1` has to be obeyed, and a hidden
	// counter would ignore it.
	size_t index = 1;
	if (std::string_view text; state.lookup("OPTIND", text)) {
		// CLAMPED RATHER THAN WRAPPED, which is this site's policy and not the
		// mechanism's: `OPTIND=99999999999999999999` is a value the parse below only
		// ever compares against $#, and an overflowed size_t would compare as SMALL -
		// so a clamp at the top of the range lands exactly where the "options are
		// exhausted" branch below wants it. A non-numeric OPTIND reads as 0 and is
		// restarted at 1 by the check underneath, which is where that answer already
		// lived.
		const numeric_result parsed = parse_integer(text, numeric_site::optind);
		index = parsed.status == numeric_parse::not_a_number
		        ? 0 : static_cast<size_t>(parsed.value);
	}
	// A missing, empty, zero or non-numeric OPTIND - `-1` included, since a sign
	// makes it non-numeric here - restarts the parse. POSIX specifies only the
	// value 1, and dash makes this case FATAL: `unset OPTIND` there aborts the
	// shell with "Illegal number:" from inside its assignment hook. Restarting is
	// the more useful of two unspecified answers.
	if (index < 1)
		index = 1;
	size_t offset = state.getopts_offset();
	// An OPTIND past the end means the options are exhausted, however it got there.
	// POSIX calls a modified OPTIND unspecified and the shells disagree: bash
	// clamps to $#+1 and reports the end, dash silently restarts from 1, ksh and
	// zsh report the end and leave the value. bash's is the one that cannot lose
	// arguments, so it is what this does.
	const bool zsh_step = state.like_zsh() && !state.opts().on(zsh_opt::opt::posixbuiltins);
	if (index > args.size() + 1 && !zsh_step) {
		index = args.size() + 1;
		offset = 0;
	}
	// The arguments changed between calls, or shrank under a saved offset - also
	// unspecified. Starting the word over is the only answer that cannot read off
	// the end of it.
	if (offset > 0 && !zsh_step && (index > args.size() || offset >= args[index - 1].size()))
		offset = 0;

	if (zsh_step) {
		// zsh's own: OPTIND stays on the word it reads until the next call finds
		// nothing left in it, the end leaves the name and OPTARG as they are, and
		// an option without an argument makes OPTARG empty.
		if (index > args.size())
			return 1;
		std::string_view word = args[index - 1];
		if (offset >= word.size() && offset != 0) {
			offset = 0;
			++index;
			if (index > args.size()) {
				write_optind(index, 0);
				return 1;
			}
			word = args[index - 1];
		}
		if (offset == 0) {
			const bool ends = word == "--";
			if (ends || word.size() < 2 || (word[0] != '-' && word[0] != '+')) {
				write_optind(index + (ends ? 1 : 0), 0);
				return 1;
			}
			offset = 1;
		}
		const char letter = word[offset++];
		const char signed_letter[2] = {'+', letter};
		const std::string_view found = word[0] == '+' ? std::string_view{signed_letter, 2}
		                                              : std::string_view{&letter, 1};
		const size_t place = letters.find(letter);
		if (letter == ':' || place == std::string_view::npos) {
			write_optind(index, offset);
			write(name, "?");
			write("OPTARG", quiet ? found : std::string_view{});
			if (!quiet)
				report_zsh({}, "bad option: %c%c", word[0], letter);
			return 0;
		}
		if (place + 1 < letters.size() && letters[place + 1] == ':') {
			if (offset < word.size()) {
				write_optind(index + 1, 0);
				write("OPTARG", word.substr(offset));
			} else if (index < args.size()) {
				write_optind(index + 2, 0);
				write("OPTARG", args[index]);
			} else {
				write_optind(index, offset);
				write(name, quiet ? ":" : "?");
				write("OPTARG", quiet ? found : std::string_view{});
				if (!quiet)
					report_zsh({}, "argument expected after %c%c option", word[0], letter);
				return 0;
			}
		} else {
			write_optind(index, offset);
			write("OPTARG", {});
		}
		write(name, found);
		return 0;
	}

	// End of options: no word left, a word that is not an option, or `--`. POSIX
	// requires status >0, `name` set to `?`, and OPTARG unset - the last of which
	// dash gets wrong, leaving OPTARG set to the empty string, and fails
	// getopts-p.tst's 'OPTARG is unset after parsing all options' for it.
	if (offset == 0) {
		const std::string_view word = index <= args.size() ? args[index - 1]
		                                                   : std::string_view{};
		// A lone `-` is an operand, not an option: it is a word of length 1, which
		// is why the size test comes before the letter is looked at.
		const bool is_option =
		    word.size() >= 2 && (word[0] == '-' || (plus_options && word[0] == '+'));
		if (!is_option || word == "--") {
			if (word == "--")
				++index;  // POSIX: OPTIND points PAST the `--`
			write_optind(index, 0);
			write(name, "?");
			erase("OPTARG");
			return 1;
		}
		offset = 1;  // past the `-`
	}

	const std::string_view word = args[index - 1];
	const char option = word[offset];
	// The option as the name and OPTARG get it: `x`, or `+x` from a `+` word.
	const char signed_option[2] = {'+', option};
	const std::string_view shown = word[0] == '+' ? std::string_view{signed_option, 2}
	                                              : std::string_view{&option, 1};
	++offset;
	// The word is finished the moment its last letter is taken, and the index moves
	// on then rather than at the start of the next call. Anything else would report
	// an OPTIND that points at a word with nothing left in it.
	const bool word_done = offset >= word.size();

	const size_t at = letters.find(option);
	// `:` is never an option letter, only the marker that the letter before it
	// takes an argument - so `-:` is an unknown option even though the character
	// appears in the optstring. Without this test, `getopts a:b v -:` would parse a
	// colon as a valid option.
	if (option == ':' || at == std::string_view::npos) {
		write_optind(word_done ? index + 1 : index, word_done ? 0 : offset);
		write(name, "?");
		if (quiet) {
			write("OPTARG", shown);
		} else {
			erase("OPTARG");
			if (zsh_words)
				report_zsh({}, "bad option: %c%c", word[0], option);
			else
				report("getopts: illegal option -%c", option);
		}
		// Zero, not one: POSIX gives status >0 to the END of the options, and an
		// unknown option was still an option FOUND. `while getopts ...` has to keep
		// looping so the script's own `?)` case can run.
		return 0;
	}

	if (at + 1 < letters.size() && letters[at + 1] == ':') {
		if (!word_done) {
			// Adjoined: `-afoo` puts the rest of the word in OPTARG and finishes it.
			write("OPTARG", word.substr(offset));
			write_optind(index + 1, 0);
		} else if (index + 1 <= args.size()) {
			write("OPTARG", args[index]);
			write_optind(index + 2, 0);
		} else {
			// Missing argument. The option word is consumed either way, so OPTIND
			// still advances past it.
			write_optind(index + 1, 0);
			if (quiet) {
				write(name, ":");
				write("OPTARG", shown);
			} else {
				write(name, "?");
				erase("OPTARG");
				if (zsh_words)
					report_zsh({}, "argument expected after %c%c option", word[0], option);
				else
					report("getopts: option requires an argument -%c",
					       option);
			}
			return 0;
		}
	} else {
		// POSIX: OPTARG is UNSET when the option takes no argument, which is what
		// makes `${OPTARG-unset}` tell an argument-less option from an empty one.
		// dash and zsh leave the empty string here and both fail getopts-p.tst's
		// 'OPTARG is unset when option without argument is parsed'.
		erase("OPTARG");
		write_optind(word_done ? index + 1 : index, word_done ? 0 : offset);
	}

	write(name, shown);
	return 0;
}

builtin_result builtin_getopts(shell_state& state, char** argv) {
	bool refused = false;
	const int status = getopts_step(state, argv, refused);
	if (status == kGetoptsAborts) [[unlikely]]
		return {1, control_flow::exit_shell, 1, failure_kind::aborts};
	// A refused write is getopts' OWN failure: reporting an option it could not
	// record would leave `while getopts ...` looping on a variable that never
	// changes.
	if (refused && state.current_emulation().shell == emulation::bash)
		return {1};
	return {refused ? 2 : status};
}

// `let arg...`: each argument an arithmetic expression, as `(( ))`
// reads its one. Status 0 when the last is non-zero, 1 when it is zero or an
// argument failed - zsh's and bash's both - and the shell carries on.
builtin_result builtin_let(shell_state& state, char** argv) {
	const bool zsh_words = state.opts().on(zsh_opt::opt::zshdiagnostics);
	if (argv[1] == nullptr) {
		if (zsh_words)
			report_zsh("let", "not enough arguments");
		else
			report("let: expression expected");
		return {1};
	}
	arithmetic_result r;
	arithmetic_format format{};
	for (size_t i = 1; argv[i] != nullptr; ++i) {
		const std::string_view expression{argv[i]};
		r = {};
		evaluate_into(expression, state,
		              static_cast<arith_modes>(state.arithmetic_mode() | arith_blank_zero), r, &format);
		if (!r.ok) {
			if (!r.assignment_refused) {
				if (zsh_words)
					report_zsh({}, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
				else
					report("let: arithmetic expression: %s: \"%s\"",
					       r.error != nullptr ? r.error : "invalid expression", argv[i]);
			}
			return {1};
		}
		if (!r.unset_name.empty() && state.opts().error_on_unset) {
			if (zsh_words)
				report_zsh({}, "%.*s: parameter not set", static_cast<int>(r.unset_name.size()),
				           r.unset_name.data());
			else
				report("%.*s: parameter not set", static_cast<int>(r.unset_name.size()),
				       r.unset_name.data());
			return {1};
		}
	}
	const bool truth = r.formatted ? format.truth(r.value) : r.value != 0;
	return {truth ? 0 : 1};
}

builtin_result builtin_times(shell_state& state, char** argv) {
	if (zsh_refuses_count(state, "times", argv + 1, 0, 0))
		return kZshRefused;
	// The shell's own user and system time, then its waited-for children's, in
	// POSIX's `%dm%fs` shape with bash's three decimals (#273: this printed
	// zeros, a stub that succeeds). getrusage rather than times(3), whose clock
	// ticks are coarser than the microseconds rusage carries.
	const auto print = [](const timeval& t) {
		const long long ms = static_cast<long long>(t.tv_sec) * 1000 + t.tv_usec / 1000;
		std::printf("%lldm%lld.%03llds", ms / 60000, (ms / 1000) % 60, ms % 1000);
	};
	struct rusage self{};
	struct rusage children{};
	::getrusage(RUSAGE_SELF, &self);
	::getrusage(RUSAGE_CHILDREN, &children);
	print(self.ru_utime);
	std::fputc(' ', stdout);
	print(self.ru_stime);
	std::fputc('\n', stdout);
	print(children.ru_utime);
	std::fputc(' ', stdout);
	print(children.ru_stime);
	std::fputc('\n', stdout);
	return {0};
}

// One `name='value'` line of an `alias` listing, quoted so the shell reads it
// back as exactly these bytes.
//
// POSIX requires the listing to be in a form that can be RE-INPUT, and a value
// containing a blank or a quote is what decides whether it really can: printing
// `e=echo hi` raw defines an alias `e` whose value is `echo` when fed back. This
// is the same defect as the `trap` listing in #33 and the `readonly` listing in
// #35, which is why it uses their quoting helper rather than a third one.
//
// The NAME is printed raw, as dash does: a name needing quotes could not have
// been written on the left of an `=` in the first place.
//
// Declared in builtins.h because `command -v` prints one too: POSIX writes an
// alias as a command line that re-creates it, so `eval "$(command -v abc)"` has
// to define the same alias the listing would.

builtin_result builtin_alias(shell_state& state, char** argv) {
	if (state.like_zsh())
		return zsh_alias(state, argv);
	// `--` as the FIRST argument is discarded. POSIX XCU 1.4 requires it of a utility
	// with no options that takes operands - "Standard utilities that do not accept
	// options, but that do accept operands, shall recognize '--' as a first argument
	// to be discarded" - and `alias` is exactly that shape: OPTIONS is "None." and
	// the operands are `alias-name[=string]`.
	//
	// dash and bash both report `--` as an alias that is not found, so this is a
	// DELIBERATE DIVERGENCE from the reference shell rather than a match for it; zsh
	// and yash conform. It is what `alias >f; unalias -a; eval alias -- $(cat f)`
	// needs, which is how alias-p.tst:93 asserts the listing is re-inputtable - a
	// name beginning with `-` would otherwise be read as an option by a shell that
	// has one.
	// zsh's `-g` (global) and `-r` (regular) flags (#347), and only those: any
	// other word starting with `-` is still an operand, so `alias -p` is still
	// the not-found lookup dash reports. A02alias's %prep runs `alias -g`. In
	// every preset, as in zsh's sh emulation.
	enum class kind : std::uint8_t { any, regular, global };
	kind which = kind::any;
	size_t first = 1;
	for (; argv[first] != nullptr; ++first) {
		const std::string_view w{argv[first]};
		if (w.size() < 2 || w[0] != '-' || w.find_first_not_of("gr", 1) != std::string_view::npos)
			break;
		which = w.back() == 'g' ? kind::global : kind::regular;
	}
	const bool bash = state.current_emulation().shell == emulation::bash;
	bool list = false;
	if (first == 1) {
		// bash's `alias -p` lists before it reads its operands.
		if (bash && argv[1] != nullptr && std::strcmp(argv[1], "-p") == 0) {
			list = true;
			first = 2;
		} else {
			first = first_operand(argv);
		}
	}

	// No operands: every alias, sorted. It printed NOTHING before - a listing that
	// produces no output fails every case that inspects one, and it made `unalias -a`
	// look correct while doing nothing (#40).
	if (list || argv[first] == nullptr) {
		for (const auto& row : state.aliases())
			if (which == kind::any || state.alias_is_global(row.name) == (which == kind::global))
				print_alias(state, row.name, row.value);
		if (argv[first] == nullptr)
			return {0};
	}
	int status = 0;
	for (size_t i = first; argv[i] != nullptr; ++i) {
		const std::string_view arg{argv[i]};
		// The `=` is searched from the SECOND byte, so `=foo` is a lookup of an alias
		// named `=foo` rather than an assignment to the empty name. dash does the
		// same, and POSIX gives `alias` no options at all - which is why `-p` is an
		// operand here and not a flag, and is reported as not found.
		if (const size_t eq = arg.find('=', 1); eq != std::string_view::npos) {
			state.set_alias(arg.substr(0, eq), arg.substr(eq + 1));
			state.set_alias_global(arg.substr(0, eq), which == kind::global);
		} else if (std::string_view value; state.find_alias(arg, value)) {
			print_alias(state, arg, value);
		} else {
			// zsh says it with the status alone.
			if (!state.like_zsh())
				report("alias: %.*s: not found",
				       static_cast<int>(arg.size()), arg.data());
			status = 1;
		}
	}
	return {status};
}

// --- `bind` ----------------------------------------------------------------
//
// zsh's `bindkey`, spelled the way #117 decided: `-l` lists keymaps, `-N`
// creates one (optionally as a copy), `-m` selects which keymap the operands
// apply to. There is no map-vs-noremap pair, because a binding names an ACTION
// and never a key sequence, so there is nothing for a second form to
// distinguish - the whole of vim's `:map` family collapses to one verb here.
//
// It reaches the keymap registry through `binding_console` and by no other
// route; see the note in builtins.h for why that indirection exists rather than
// a direct call.
builtin_result bind_without_an_editor() {
	// Not a usage error: the command line was right and there was nowhere to
	// apply it. `failure_kind::operational` keeps `bind ... || true` from ending
	// a non-interactive script, which is the shape an rc file guarded for both
	// kinds of shell is written in.
	report("bind: no line editor in this shell");
	return {1, control_flow::normal, 1, failure_kind::operational};
}

int report_bind_outcome(binding_console::outcome what, std::string_view subject) {
	switch (what) {
	case binding_console::outcome::ok:
		return 0;
	case binding_console::outcome::no_such_keymap:
		report("bind: %.*s: no such keymap",
		       static_cast<int>(subject.size()), subject.data());
		return 1;
	case binding_console::outcome::no_such_action:
		report("bind: %.*s: no such action",
		       static_cast<int>(subject.size()), subject.data());
		return 1;
	case binding_console::outcome::bad_notation:
		report("bind: %.*s: not a key sequence",
		       static_cast<int>(subject.size()), subject.data());
		return 1;
	}
	return 1;
}

// `bind`'s table. It is leshper's builtin rather than POSIX's, and the third
// consumer the substrate placement of lesh::args was argued from (#148).
struct bind_opts {
	bool list_actions = false;   // -a
	bool list_keymaps = false;   // -l
	bool unbind = false;         // -r
	bool run_function = false;   // -x
	std::string_view keymap{};   // -m KEYMAP
	std::string_view create{};   // -N NAME
};

constexpr auto kBind = args::spec<bind_opts>(
	args::option{'a', args::field<&bind_opts::list_actions>}
		.help("write the action names"),
	args::option{'l', args::field<&bind_opts::list_keymaps>}
		.help("write the keymap names"),
	args::option{'m', args::field<&bind_opts::keymap>, args::value("KEYMAP")}
		.help("act on KEYMAP rather than the current one"),
	args::option{'N', args::field<&bind_opts::create>, args::value("NAME")}
		.help("create keymap NAME, optionally copying an existing one"),
	args::option{'r', args::field<&bind_opts::unbind>}
		.help("unbind each KEYS operand"),
	args::option{'x', args::field<&bind_opts::run_function>}
		.help("bind KEYS to run shell function FUNCTION with the terminal"));

// One binding as `bind` prints it: the operands that would make it again. A
// binding `bind -x` made prints as `-x KEYS FUNCTION` rather than as the action
// the editor holds for it, which is a name nobody typed (#186).
void print_binding(const binding_console& console, std::string_view keys,
                   std::string_view action, tl::small_string& function) {
	if (console.function_of(action, function))
		std::printf("-x %.*s %s\n", static_cast<int>(keys.size()), keys.data(),
		            function.c_str());
	else
		std::printf("%.*s %.*s\n", static_cast<int>(keys.size()), keys.data(),
		            static_cast<int>(action.size()), action.data());
}

builtin_result builtin_bind(shell_state& state, char** argv) {
	if (state.current_emulation().shell == emulation::bash && !is_lesh_bind(argv))
		return run_bash_bind(state, argv);
	binding_console* console = state.console();

	// Options first, POSIX-style, and `--` ends them. Read before the console is
	// consulted so that a malformed command line is a malformed command line in
	// every shell, interactive or not.
	//
	// `bind -memacs` NOW WORKS, and did not before: the loop this replaces compared
	// whole words, so `-m` took the next word and the attached spelling every other
	// option-taking utility in the tree accepts was an unknown option. XBD 12.2
	// Guideline 7 gives a row no say in which spelling it takes, which is half of
	// what the thirteen loops disagreed about.
	const auto parsed = args::parse(kBind, argv);
	if (parsed.err)
		return {report_option_error("bind", parsed.err)};
	const std::string_view keymap = parsed.opts.keymap;
	const bool list_keymaps = parsed.opts.list_keymaps;
	const std::string_view create = parsed.opts.create;
	size_t at = static_cast<size_t>(parsed.rest - argv);

	// `bind -a` (#256): zsh's `zle -la`. A verb of its own, so it takes nothing
	// else - not even `-m`, because an action belongs to no keymap.
	if (parsed.opts.list_actions) {
		if (list_keymaps || parsed.opts.unbind || parsed.opts.run_function
		    || !create.empty() || !keymap.empty()) {
			report("bind: -a cannot be combined with -l, -m, -N, -r or -x");
			return {2};
		}
		if (argv[at] != nullptr) {
			report("bind: -a takes no operands");
			return {2};
		}
	}
	// `bind [-m KEYMAP] -r KEYS...` (#256): zsh's `bindkey -r`, one or more
	// sequences, and `-m` is the only option that means anything beside it.
	if (parsed.opts.unbind) {
		if (list_keymaps || parsed.opts.run_function || !create.empty()) {
			report("bind: -r cannot be combined with -l, -N or -x");
			return {2};
		}
		if (argv[at] == nullptr) {
			report("bind: -r takes at least one key sequence");
			return {2};
		}
	}
	if (list_keymaps && (!create.empty() || argv[at] != nullptr)) {
		report("bind: -l takes no operands");
		return {2};
	}
	// `bind -x KEYS FUNCTION` (#186): exactly two operands, and nothing else to
	// do in the same breath. bash spells the pair as one `"keys": command`
	// operand; lesh's keys are vim notation and its operands are words, so the
	// pair is two of them - the shape `bind KEYS ACTION` already has.
	if (parsed.opts.run_function) {
		if (list_keymaps || !create.empty()) {
			report("bind: -x cannot be combined with -l or -N");
			return {2};
		}
		if (argv[at] == nullptr || argv[at + 1] == nullptr || argv[at + 2] != nullptr) {
			report("bind: -x takes a key sequence and a function name");
			return {2};
		}
		if (argv[at + 1][0] == '\0') {
			report("bind: -x: empty function name");
			return {2};
		}
	}
	if (console == nullptr)
		return bind_without_an_editor();

	if (parsed.opts.run_function) {
		const std::string_view keys{argv[at]};
		const binding_console::outcome what =
			console->bind_function(keymap, keys, std::string_view{argv[at + 1]});
		return {report_bind_outcome(what, what == binding_console::outcome::no_such_keymap
		                                      ? keymap : keys)};
	}

	if (parsed.opts.list_actions) {
		// A `-x` function's action shows as the function's name: the one the
		// user typed, and the one `bind`'s listing prints. Two keys bound to one
		// function share one action, so it appears once. Sorted again, because
		// the function's name need not sort where `function_...` does.
		tl::vector<tl::small_string> names;
		console->action_names(names);
		tl::small_string function;
		for (tl::small_string& one : names)
			if (console->function_of(one, function))
				one = function;
		std::sort(names.begin(), names.end());
		names.erase(std::unique(names.begin(), names.end()), names.end());
		for (const tl::small_string& one : names)
			std::printf("%s\n", one.c_str());
		return {0};
	}

	if (parsed.opts.unbind) {
		// Each sequence in turn. One nothing binds is not an error (zsh's
		// `bindkey -r`, bash's `bind -r` and fish's `bind -e` all answer 0), and
		// only the exact sequence goes: a longer binding it is a prefix of stays,
		// as in zsh. A bad sequence is reported and the rest still go.
		int status = 0;
		for (; argv[at] != nullptr; ++at) {
			const std::string_view keys{argv[at]};
			const binding_console::outcome what = console->bind_key(keymap, keys, {});
			if (what == binding_console::outcome::no_such_keymap)
				return {report_bind_outcome(what, keymap)};
			if (what != binding_console::outcome::ok)
				status = report_bind_outcome(what, keys);
		}
		return {status};
	}

	if (list_keymaps) {
		tl::vector<tl::small_string> names;
		console->keymap_names(names);
		for (const tl::small_string& one : names)
			std::printf("%s\n", one.c_str());
		return {0};
	}

	if (!create.empty()) {
		// `bind -N new [from]`: the copy operand is optional, and a second one is
		// a mistake rather than something silently ignored.
		const std::string_view from = argv[at] != nullptr ? std::string_view{argv[at]}
		                                                  : std::string_view{};
		if (argv[at] != nullptr && argv[at + 1] != nullptr) {
			report("bind: -N takes at most one keymap to copy");
			return {2};
		}
		const binding_console::outcome what = console->create_keymap(create, from);
		return {report_bind_outcome(what, from)};
	}

	// No operands: list what the keymap holds, the way `alias` with no operands
	// lists every alias - and in the same re-inputtable shape, so that
	// `bind -m emacs > f` and reading `f` back rebuilds the table.
	if (argv[at] == nullptr) {
		tl::vector<std::pair<tl::small_string, tl::small_string>> bindings;
		const binding_console::outcome what = console->list_bindings(keymap, bindings);
		if (what != binding_console::outcome::ok)
			return {report_bind_outcome(what, keymap)};
		tl::small_string function;
		for (const auto& [keys, action] : bindings)
			print_binding(*console, keys, action, function);
		return {0};
	}

	const std::string_view keys{argv[at]};
	if (argv[at + 1] == nullptr) {
		// One operand: a query. Prints nothing for an unbound sequence and
		// answers 1, so `bind '<C-w>' > /dev/null` is a test.
		tl::small_string action;
		const binding_console::outcome what = console->lookup_key(keymap, keys, action);
		if (what != binding_console::outcome::ok)
			return {report_bind_outcome(what, what == binding_console::outcome::no_such_keymap
			                                      ? keymap : keys)};
		if (action.empty())
			return {1};
		tl::small_string function;
		print_binding(*console, keys, action, function);
		return {0};
	}

	if (argv[at + 2] != nullptr) {
		report("bind: too many operands");
		return {2};
	}
	// A zle widget name is an alias of the lesh action it is (#298), read
	// through `bindkey`'s table, so a zshrc's widget names carry over.
	std::string_view action{argv[at + 1]};
	const zle::widget_answer widget =
		zle::widget(action, zle::family_of(keymap.empty() ? std::string_view{"emacs"} : keymap));
	if (widget.what == zle::widget_answer::kind::mapped
	    || widget.what == zle::widget_answer::kind::unbind)
		action = widget.action;
	else if (widget.what == zle::widget_answer::kind::unmapped) {
		report("bind: %.*s: no lesh equivalent for this zsh widget",
		       static_cast<int>(action.size()), action.data());
		return {1};
	}
	const binding_console::outcome what = console->bind_key(keymap, keys, action);
	if (what == binding_console::outcome::no_such_keymap)
		return {report_bind_outcome(what, keymap)};
	if (what == binding_console::outcome::no_such_action)
		return {report_bind_outcome(what, action)};
	return {report_bind_outcome(what, keys)};
}

// --- `leshper` -------------------------------------------------------------
//
// The editor's verbs, from shell code (#186 step 2): `zle accept-line` and
// `zle reset-prompt` in zsh's widgets, spelled after the editor because the
// owner named the door after it (Q2). It means something only inside a function
// a key is bound to with `bind -x`, and it reaches the editor through the same
// `editor_console` the four buffer variables do.
//
// ONE TABLE, `kLeshperCommands` below: every verb, sub-verb and option, with what
// runs it and the words its completion shows (#448). Dispatch reads nothing else,
// so a verb without a row does not run, and one with a row is offered.
//
// `reset-prompt` QUEUES NOTHING, and that is the honest answer rather than a
// stub: the host re-evaluates the prompt (`session::run_function` ends in
// `refresh_prompt`) and repaints the whole frame after EVERY bound function, so
// a `cd` inside one shows in the prompt it comes back to whether or not the
// function asked. zsh repaints only when asked; a widget written for zsh asks,
// and here the asking is accepted and costs nothing.
const leshper_command* leshper_command_named(std::string_view under, std::string_view name) noexcept;

// `leshper import SOURCE [PATH]` (#251): another tool's data merged into
// lesh's own, idempotently. Not an editor verb - it works at any prompt, not
// only inside a bound function.
builtin_result operational_failure() {
	return {1, control_flow::normal, 1, failure_kind::operational};
}

builtin_result import_zoxide(shell_state& state, char** operands) {
	const char* const path = operands[0];
	directory_console* const directories = state.directories();
	if (directories == nullptr) {
		report("leshper: import zoxide: no directory store in this shell");
		return operational_failure();
	}
	tl::small_string line;
	if (!directories->import_zoxide(path != nullptr ? std::string_view{path} : std::string_view{},
	                                line)) {
		report("leshper: import zoxide: %s", line.c_str());
		return operational_failure();
	}
	std::printf("%s\n", line.c_str());
	return {0};
}

// `leshper import atuin [path]` (#251). NOT an editor verb - it needs no bound
// function and works in a script - so it is answered before the verb table and
// through the history console rather than the editor's. One line out on
// success, the one the ticket asks for; the path defaults the way atuin's own
// does, read from the shell's variables so `ATUIN_DB_PATH=... leshper import
// atuin` means what it says.
builtin_result import_atuin(shell_state& state, char** operands) {
	const char* const operand = operands[0];
	tl::small_string path;
	if (operand != nullptr) {
		path = operand;
	} else {
		std::string_view value;
		if (state.lookup("ATUIN_DB_PATH", value) && !value.empty())
			path.assign(value);
		else if (state.lookup("XDG_DATA_HOME", value) && !value.empty() && value.front() == '/')
			path.assign(value).append("/atuin/history.db");
		else if (state.lookup("HOME", value) && !value.empty())
			path.assign(value).append("/.local/share/atuin/history.db");
		else {
			report("leshper: import: atuin: HOME not set");
			return {1, control_flow::normal, 1, failure_kind::operational};
		}
	}
	history_console* const history = state.history();
	if (history == nullptr) {
		report("leshper: import: no history in this shell");
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	const history_console::import_result done = history->import_atuin(path);
	if (!done.error.empty()) {
		report("leshper: import: %s: %s", path.c_str(), done.error.c_str());
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	std::printf("imported %zu, skipped %zu\n", done.imported, done.skipped);
	std::fflush(stdout);
	return {0};
}

builtin_result leshper_import(shell_state& state, char** operands) {
	if (operands[0] == nullptr) {
		report("leshper: import: missing source (atuin or zoxide)");
		return {2};
	}
	if (operands[1] != nullptr && operands[2] != nullptr) {
		report("leshper: import: too many operands");
		return {2};
	}
	if (const leshper_command* const source = leshper_command_named("import", operands[0]))
		return source->run(state, operands + 1);
	report("leshper: import: %s: no such source", operands[0]);
	return {2};
}

// `leshper lua reload` (#277): the session's config, run again in its own Lua
// state. Interactive only - a script has no session config - and quiet on
// success; a warning or the error went to stderr as the file ran.
builtin_result leshper_lua_reload(shell_state& state, char** operands) {
	if (operands[0] != nullptr) {
		report("leshper: lua reload: too many operands");
		return {2};
	}
	lua_console* const lua = state.lua();
	if (state.note_unscoped(shell_state::unscoped::lua))
		return {0};
	const int status = lua == nullptr ? -1 : lua->reload();
	if (status < 0) {
		report("leshper: lua reload: no config loaded in this shell");
		return {2};
	}
	return {status};
}

// `leshper lua types [--luarc]` (#287): installs the definitions an editor's Lua
// language server reads. In a script too, as a check runs in one.
builtin_result leshper_lua_types(shell_state& state, char** operands) {
	bool luarc = false;
	for (char** at = operands; *at != nullptr; ++at) {
		if (leshper_command_named("lua types", *at) == nullptr) {
			report("leshper: lua types: %s: %s", *at,
			       (*at)[0] == '-' ? "no such option" : "too many operands");
			return {2};
		}
		luarc = true;  // the one option there is
	}
	lua_console* const lua = state.lua();
	if (lua == nullptr) {
		report("leshper: lua types: no Lua in this shell");
		return operational_failure();
	}
	tl::small_string out;
	tl::small_string error;
	const int status = lua->types(luarc, out, error);
	std::fwrite(out.data(), 1, out.size(), stdout);
	if (status != 0) {
		report("leshper: lua types: %s", error.c_str());
		return operational_failure();
	}
	return {0};
}

// `leshper lua check [FILE]` (#277). Not an editor verb either: a check builds
// its own scratch world and applies nothing, so it runs in a script too. The
// report goes to standard output; the status is the check's.
builtin_result leshper_lua_check(shell_state& state, char** operands) {
	if (operands[0] != nullptr && operands[1] != nullptr) {
		report("leshper: lua check: too many operands");
		return {2};
	}
	lua_console* const lua = state.lua();
	if (lua == nullptr) {
		report("leshper: lua check: no Lua in this shell");
		return operational_failure();
	}
	tl::small_string out;
	const int status =
		lua->check(operands[0] != nullptr ? std::string_view{operands[0]} : std::string_view{}, out);
	std::fwrite(out.data(), 1, out.size(), stdout);
	return {status};
}

builtin_result leshper_lua(shell_state& state, char** operands) {
	if (operands[0] == nullptr) {
		report("leshper: lua: missing verb (check, reload or types)");
		return {2};
	}
	if (const leshper_command* const verb = leshper_command_named("lua", operands[0]))
		return verb->run(state, operands + 1);
	report("leshper: lua: %s: no such verb", operands[0]);
	return {2};
}

// `leshper convert [FILE] [--stdout] [-o DIR]` (#412): a zsh or sh config as an
// init.lua and the shell files it sources. It reads one file, runs none of it,
// and works in a script too. The report never holds a value; with `--stdout` it
// goes to standard error, beside the files.
builtin_result leshper_convert(shell_state& state, char** operands) {
	std::string_view file;
	std::string_view directory;
	bool to_stdout = false;
	bool options = true;
	for (char** at = operands; *at != nullptr; ++at) {
		const std::string_view word{*at};
		if (options && word == "--") {
			options = false;
		} else if (options && word == "--stdout") {
			to_stdout = true;
		} else if (options && word.starts_with("-o")) {
			directory = word.substr(2);
			if (directory.empty() && at[1] != nullptr)
				directory = *++at;
			if (directory.empty()) {
				report("leshper: convert: -o: missing directory");
				return {2};
			}
		} else if (options && word.starts_with('-') && word.size() > 1) {
			report("leshper: convert: %s: no such option", *at);
			return {2};
		} else if (!file.empty() || word.empty()) {
			report(word.empty() ? "leshper: convert: empty file name"
			                    : "leshper: convert: too many operands");
			return {2};
		} else {
			file = word;
		}
	}
	lua_console* const lua = state.lua();
	if (lua == nullptr) {
		report("leshper: convert: no Lua in this shell");
		return operational_failure();
	}
	tl::small_string out;
	tl::small_string lines;
	tl::small_string error;
	const int status = lua->convert(file, directory, to_stdout, out, lines, error);
	if (status != 0) {
		report("leshper: convert: %s", error.c_str());
		return operational_failure();
	}
	std::fwrite(out.data(), 1, out.size(), stdout);
	if (to_stdout)
		std::fflush(stdout);
	std::fwrite(lines.data(), 1, lines.size(), to_stdout ? stderr : stdout);
	return {0};
}

// `leshper prompt [THEME]` (#514): the prompt themes, or one of them as it looks
// here. It sets nothing; `lesh.prompt.preset` in init.lua does.
builtin_result leshper_prompt(shell_state& state, char** operands) {
	if (operands[0] != nullptr && operands[1] != nullptr) {
		report("leshper: prompt: too many operands");
		return {2};
	}
	lua_console* const lua = state.lua();
	if (lua == nullptr) {
		report("leshper: prompt: no Lua in this shell");
		return operational_failure();
	}
	tl::small_string out;
	if (operands[0] == nullptr) {
		lua->themes(out);
	} else {
		tl::small_string error;
		if (lua->show_theme(operands[0], out, error) != 0) {
			report("leshper: prompt: %s", error.c_str());
			return operational_failure();
		}
	}
	std::fwrite(out.data(), 1, out.size(), stdout);
	return {0};
}

// `leshper plugins [NAME]` (#519): the alias packs with a `*` for those that are on and
// below them the user's own plugins (#540), or what one is. It turns none on;
// `lesh.plugins` in init.lua does.
builtin_result leshper_plugins(shell_state& state, char** operands) {
	if (operands[0] != nullptr && operands[1] != nullptr) {
		report("leshper: plugins: too many operands");
		return {2};
	}
	output_sink out{state.captured_output()};
	const auto column = [&](std::string_view text, size_t width) {
		out.put(text);
		for (size_t i = text.size(); i < width + 2; ++i)
			out.put(' ');
	};
	size_t width = 0;
	if (operands[0] == nullptr) {
		for (size_t p = 0; p < alias_packs::kPacks; ++p)
			width = std::max(width, alias_packs::pack(p).name.size());
		for (size_t p = 0; p < alias_packs::kPacks; ++p) {
			const alias_packs::pack_info one = alias_packs::pack(p);
			out.put(state.pack_is_on(p) ? "* " : "  ");
			column(one.name, width);
			tl::small_string count;
			if (one.aliases != 0)
				count.append(tl::decimal{one.aliases}).append(" aliases");
			column(count, 11);
			out.put(one.about);
			out.put('\n');
		}
		tl::small_string own;
		if (lua_console* const lua = state.lua(); lua != nullptr)
			lua->own_plugins(own);
		if (!own.empty()) {
			out.put("\nyours:\n");
			out.put(own);
		}
		return {0};
	}
	const size_t pack = alias_packs::pack_named(operands[0]);
	if (pack == alias_packs::kNone) {
		tl::small_string own;
		if (lua_console* const lua = state.lua(); lua != nullptr && lua->own_plugin(operands[0], own)) {
			out.put(own);
			return {0};
		}
		report("leshper: plugins: no plugin '%s'; `leshper plugins` lists them", operands[0]);
		return operational_failure();
	}
	const bool on = state.pack_is_on(pack);
	if (alias_packs::pack(pack).aliases == 0) {
		out.put(alias_packs::pack(pack).about);
		out.put('\n');
	}
	for (size_t row = 0; row < alias_packs::rows(); ++row)
		if (const alias_packs::row_info one = alias_packs::row(row); one.pack == pack)
			width = std::max(width, one.name.size());
	for (size_t row = 0; row < alias_packs::rows(); ++row) {
		const alias_packs::row_info one = alias_packs::row(row);
		if (one.pack != pack)
			continue;
		column(one.name, width);
		out.put(one.text);
		std::string_view now;
		if (on && state.pack_row_hidden(row))
			out.put("  (left out)");
		else if (on && (!state.find_alias(one.name, now) || !alias_packs::owns(now)))
			out.put("  (yours of this name wins)");
		out.put('\n');
	}
	return {0};
}

// A row stands after the one it is under. One without `run` is an editor's verb,
// or an option its command reads.
constexpr leshper_command kLeshperCommands[] = {
	{"", "accept-line", "run the line when the bound function ends", "", nullptr, "accept_line"},
	{"", "plugins", "list the plugins, or what one is", "PLUGIN", &leshper_plugins},
	{"", "prompt", "list the prompt themes, or show one", "THEME", &leshper_prompt},
	{"", "reset-prompt", "draw the prompt again when the bound function ends"},
	{"", "convert", "turn a .zshrc into an init.lua", "FILE", &leshper_convert},
	{"convert", "--stdout", "print the files and write none"},
	{"convert", "-o", "the directory to write into", "DIR"},
	{"", "import", "take over another tool's data", "", &leshper_import},
	{"import", "atuin", "atuin's history", "PATH", &import_atuin},
	{"import", "zoxide", "zoxide's directories", "PATH", &import_zoxide},
	{"", "lua", "the Lua configuration", "", &leshper_lua},
	{"lua", "check", "look for mistakes in a config without applying it", "FILE", &leshper_lua_check},
	{"lua", "reload", "run this session's config again", "", &leshper_lua_reload},
	{"lua", "types", "write the type definitions a Lua language server reads", "", &leshper_lua_types},
	{"lua types", "--luarc", "also write .luarc.json beside init.lua"},
};

const leshper_command* leshper_command_named(std::string_view under, std::string_view name) noexcept {
	for (const leshper_command& row : kLeshperCommands)
		if (row.under == under && row.name == name)
			return &row;
	return nullptr;
}

// No options beyond `--`: a zero-row spec, `help`'s shape, so `leshper -x` is
// the usage error every other builtin gives for an option it does not know.
struct leshper_opts {};
constexpr auto kLeshper = args::spec<leshper_opts>();

builtin_result builtin_leshper(shell_state& state, char** argv) {
	const auto parsed = args::parse(kLeshper, argv);
	if (parsed.err)
		return {report_option_error("leshper", parsed.err)};
	char** const at = parsed.rest;

	// THE COMMAND LINE FIRST, `bind`'s order: a wrong command line is wrong in
	// every shell, editing or not.
	if (at[0] == nullptr) {
		report("leshper: missing verb (accept-line, convert, plugins, prompt, reset-prompt, import or lua)");
		return {2};
	}
	const std::string_view verb{at[0]};
	const leshper_command* const found = leshper_command_named("", verb);
	if (found != nullptr && found->run != nullptr)
		return found->run(state, at + 1);
	if (at[1] != nullptr) {
		report("leshper: too many operands");
		return {2};
	}
	if (found == nullptr) {
		report("leshper: %.*s: no such verb", static_cast<int>(verb.size()), verb.data());
		return {2};
	}

	// NOT EDITING: no console at all (a script, `lesh -c`), or one that is not
	// inside a bound function. One wording for both, the four variables' own -
	// and operational rather than usage, `bind`'s reason: the command line was
	// right and there was nothing to apply it to.
	editor_console* const editor = state.editor();
	if (editor == nullptr || !editor->editing()) {
		report("leshper: %.*s: not editing", static_cast<int>(verb.size()), verb.data());
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	if (!found->action.empty()
	    && editor->queue_action(found->action) != editor_console::outcome::ok) {
		report("leshper: %.*s: not editing", static_cast<int>(verb.size()), verb.data());
		return {1, control_flow::normal, 1, failure_kind::operational};
	}
	return {0};
}

// --- `prompt` --------------------------------------------------------------
//
// `bind`'s shape, one console over (#157, spec §6.10). Where `bind` is the rc
// surface for the keymap registry, this is the rc surface for the prompt engine,
// and it reaches that engine through `prompt_console` and by no other route -
// same link boundary, same reason, and the header's note on `binding_console`
// covers both. This file includes no leshper header, and the link graph is what
// enforces that rather than a reviewer: `lesh_runtime` does not link
// `lesh_leshper`, so a direct call would not build.
//
// THE WHOLE COMMAND LINE, since it is small enough to write down:
//
//     prompt                 write the left prompt's template
//     prompt -c              write the continuation prompt's template
//     prompt TEMPLATE        set the left prompt
//     prompt -c TEMPLATE     set the continuation prompt
//     prompt -l              write the registered module names, sorted
//     prompt -r              put the shipped default back on BOTH prompts
//
// A GETTER AND A SETTER ON THE SAME WORD, which is `bind`'s arrangement too and
// deliberately not a `-p` for the reading form: a prompt has exactly one
// configuration per surface, so the operand's presence already says which of the
// two was meant, and an option to say it again could only ever disagree.
//
// `-r` TAKES NO SURFACE ON PURPOSE. It is the undo, and the thing being undone
// is a session's worth of rc-file configuration across both prompts; a `-r -c`
// that reset only half would leave a shell in a state no rc file ever put it in,
// which is a worse thing to be able to reach than a slightly blunter reset. So
// `-c` with `-r` is a usage error rather than a narrowing, and the same for
// `-l`, which reads a registry that has no surface at all.

builtin_result prompt_without_an_editor() {
	// `bind`'s answer, word for word and status for status. A non-interactive
	// shell has no prompt engine for the same reason it has no keymaps, and an rc
	// file guarded for both kinds of shell must not die here - so this is an
	// OPERATIONAL failure and not a usage error.
	report("prompt: no line editor in this shell");
	return {1, control_flow::normal, 1, failure_kind::operational};
}

// One switch for the console's whole outcome space, `report_bind_outcome`'s
// opposite number.
//
// The switch is TOTAL over an enum of two, and it stays a switch rather than a
// bool for the same reason the builtin registry has a static_assert: the day a
// verb is added to the console with an outcome of its own, the compiler names
// this function rather than letting the new row fall through to a status with
// no diagnostic. (It once had four rows; the two for the per-element assembly
// verbs went with the verbs - see the enum's own note.)
//
// `detail` is the console's own sentence for `bad_template` and is printed
// verbatim: the parser lives across the boundary, so only it can say what was
// wrong with the bytes.
int report_prompt_outcome(prompt_console::outcome what, std::string_view detail) {
	switch (what) {
	case prompt_console::outcome::ok:
		return 0;
	case prompt_console::outcome::bad_template:
		report("prompt: %.*s", static_cast<int>(detail.size()), detail.data());
		return 1;
	}
	return 1;
}

struct prompt_opts {
	bool continuation = false;   // -c
	bool list_modules = false;   // -l
	bool reset = false;          // -r
};

constexpr auto kPrompt = args::spec<prompt_opts>(
	args::option{'c', args::field<&prompt_opts::continuation>}
		.help("act on the continuation prompt rather than the left one"),
	args::option{'l', args::field<&prompt_opts::list_modules>}
		.help("write the names of the modules a template may place"),
	args::option{'r', args::field<&prompt_opts::reset>}
		.help("put the shipped default back on both prompts"));

builtin_result builtin_prompt(shell_state& state, char** argv) {
	// Options first and `--` ends them, so `prompt -- -c` sets a prompt whose
	// template begins with a hyphen. Parsed through lesh::args like every other
	// builtin here (#155), which is also what makes `prompt -cr` mean what a
	// reader of any other utility expects.
	const auto parsed = args::parse(kPrompt, argv);
	if (parsed.err)
		return {report_option_error("prompt", parsed.err)};
	const prompt_opts opts = parsed.opts;
	const size_t at = static_cast<size_t>(parsed.rest - argv);
	const bool has_operand = argv[at] != nullptr;

	// THE COMMAND LINE IS CHECKED BEFORE THE CONSOLE IS ASKED FOR, `bind`'s order
	// and for `bind`'s reason: a malformed command line has to be malformed in
	// every shell, or an rc file would be validated only by the interactive one
	// that runs it and a typo would sit unnoticed in the non-interactive path.
	if (opts.list_modules && opts.reset) {
		report("prompt: -l and -r are separate commands");
		return {2};
	}
	if (opts.list_modules || opts.reset) {
		const char* const verb = opts.list_modules ? "-l" : "-r";
		if (has_operand) {
			report("prompt: %s takes no operands", verb);
			return {2};
		}
		if (opts.continuation) {
			report("prompt: -c has no meaning with %s", verb);
			return {2};
		}
	}
	if (has_operand && argv[at + 1] != nullptr) {
		// ONE operand, and a second is a mistake rather than something ignored: a
		// template is a single word, so `prompt {path} {git}` is an unquoted one and
		// silently setting it to the first half is the worst of the answers.
		report("prompt: too many operands");
		return {2};
	}

	prompt_console* console = state.prompts();
	if (console == nullptr)
		return prompt_without_an_editor();

	if (opts.list_modules) {
		// The console sorts; this only writes. Sorting here as well would be a
		// second ordering to disagree with the ABI's.
		tl::vector<tl::small_string> names;
		console->module_names(names);
		for (const tl::small_string& one : names)
			std::printf("%s\n", one.c_str());
		return {0};
	}

	if (opts.reset) {
		// Both surfaces, and the second is attempted even though the first cannot
		// fail today - `use_default` puts back a table that is `constexpr`, so
		// there is nothing for it to refuse. Written as two checked calls because
		// the alternative is a silent half-reset the day that stops being true.
		const prompt_console::outcome left =
			console->use_default(prompt_console::surface::left);
		if (left != prompt_console::outcome::ok)
			return {report_prompt_outcome(left, {})};
		const prompt_console::outcome carried_on =
			console->use_default(prompt_console::surface::continuation);
		return {report_prompt_outcome(carried_on, {})};
	}

	const prompt_console::surface which = opts.continuation
		? prompt_console::surface::continuation
		: prompt_console::surface::left;

	if (!has_operand) {
		// The SOURCE STRING, not a rendering: `prompt > f` and reading `f` back
		// re-inputs the configuration, which is the round trip `bind -m emacs > f`
		// already promises one seam over. An unconfigured surface answers empty and
		// prints an empty line rather than nothing at all, so the output has one
		// line per invocation whatever the state.
		tl::small_string text;
		console->text(which, text);
		std::printf("%.*s\n", static_cast<int>(text.size()), text.data());
		return {0};
	}

	// The template is parsed ONCE, here, and the swap is the console's to make
	// atomic: a refusal leaves the prompt that was already standing. So there is
	// nothing to undo on this side of the failure - only something to report.
	tl::small_string error;
	const prompt_console::outcome what = console->set(which, argv[at], error);
	return {report_prompt_outcome(what, error)};
}

// `unalias -a`, and the one letter POSIX gives it.
//
// `unalias -Z` USED TO BE AN OPERAND - an alias named `-Z`, reported as not found
// at status 1 - because the loop only ever compared argv[1] with `-a`. POSIX gives
// `unalias` an OPTIONS section, so a word in option position that names no option
// is a usage error, and dash, bash and zsh all say so. Measured at 634e4c8:
//
//     lesh   unalias -Z   unalias: -Z: not found         status 1
//     dash   unalias -Z   unalias: Illegal option -Z     status 2
//     bash   unalias -Z   unalias: -Z: invalid option    status 2
//     zsh    unalias -Z   unalias: bad option: -Z        status 1
//
// `alias` is the opposite case and keeps its operand reading: POSIX gives it no
// options at all ("OPTIONS: None."), so `alias -Z` is a lookup of an alias named
// `-Z` - which is dash's answer too, and what alias-p.tst:93's re-input round trip
// needs.
struct unalias_opts {
	bool all = false;  // -a
};

constexpr auto kUnalias = args::spec<unalias_opts>(
	args::option{'a', args::field<&unalias_opts::all>}.help("remove every alias"));

builtin_result builtin_unalias(shell_state& state, char** argv) {
	if (state.like_zsh())
		return zsh_unalias(state, argv);
	// `-a` removes every alias. It used to be looked up as the NAME `-a`, which
	// removed nothing and reported nothing - and the case that asserts it passed
	// anyway, because `alias` printed nothing to compare against. Two silent
	// failures cancelling out is exactly what #38 found in sigurg5-p.tst.
	//
	// POSIX puts the options first and `--` after them, so `unalias -a` is an
	// option and `unalias -- -a` removes an alias whose name is `-a`. The table
	// orders the two without a fast path in front of it.
	const auto parsed = args::parse(kUnalias, argv);
	if (parsed.err)
		return {report_option_error("unalias", parsed.err)};
	if (parsed.opts.all) {
		state.clear_aliases();
		return {0};
	}
	if (zsh_refuses_count(state, "unalias", parsed.rest, 1, SIZE_MAX))
		return kZshRefused;
	int status = 0;
	for (size_t i = static_cast<size_t>(parsed.rest - argv); argv[i] != nullptr; ++i) {
		// POSIX: removing an alias that does not exist is an ERROR. Returning 0 made
		// `unalias true; unalias true` succeed twice.
		if (!state.unset_alias(argv[i])) {
			report("unalias: %s: not found", argv[i]);
			status = 1;
		}
	}
	return {status};
}

// zsh's `shift [-p] [n] [name...]` (B08shift), in the zsh and lesh presets:
// `-p` takes from the end, each name is an Array shifted instead of the
// positional parameters, and n is arithmetic. A name that is no Array is passed
// over in silence. Every refusal is status 1 and the shell goes on, as zsh's
// shift is no special builtin there.
constexpr builtin_result kShiftRefused{1, control_flow::normal, 1, failure_kind::operational};

[[gnu::cold]] builtin_result zsh_shift(shell_state& state, char** argv) {
	bool pop = false;
	size_t at = 1;
	for (; is_option_word(state, argv[at]); ++at) {
		const std::string_view word{argv[at]};
		if (ends_options(state, argv[at])) {
			++at;
			break;
		}
		// `-1` is a count, and refused as one below.
		if (word[1] >= '0' && word[1] <= '9')
			break;
		for (size_t k = 1; k < word.size(); ++k) {
			if (word[k] != 'p') {
				report_zsh("shift", "bad option: -%c", word[k]);
				return kShiftRefused;
			}
		}
		pop = true;
	}
	int64_t count = 1;
	// A first operand naming an Array is a name, as zsh's getaparam decides.
	if (argv[at] != nullptr && !(state.is_array(argv[at]) && !state.is_hash(argv[at]))) {
		arithmetic_result r;
		evaluate_into(argv[at], state,
		              static_cast<arith_modes>(state.arithmetic_mode() | arith_blank_zero), r);
		if (!r.ok) {
			if (!r.assignment_refused)
				report_zsh("shift", "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
			return kShiftRefused;
		}
		count = r.value;
		++at;
		if (count < 0) {
			report_zsh("shift", "argument to shift must be non-negative");
			return kShiftRefused;
		}
	}
	const auto too_many = [] {
		report_zsh("shift", "shift count must be <= $#");
		return kShiftRefused;
	};
	if (argv[at] == nullptr) {
		const size_t have = state.positional_count();
		if (static_cast<uint64_t>(count) > have)
			return too_many();
		if (!pop) {
			(void)state.shift_positional(static_cast<size_t>(count));
			return {0};
		}
		tl::vector<std::string_view> kept;
		kept.reserve(have - static_cast<size_t>(count));
		for (size_t i = 1; i + static_cast<size_t>(count) <= have; ++i) {
			std::string_view one;
			(void)state.positional_at(i, one);
			kept.push_back(one);
		}
		// The views point into the frame set_positional replaces: copied out first.
		tl::vector<tl::string> held;
		held.reserve(kept.size());
		for (const std::string_view one : kept)
			held.emplace_back(one);
		for (size_t i = 0; i < held.size(); ++i)
			kept[i] = held[i].view();
		state.set_positional(std::span<const std::string_view>{kept.data(), kept.size()});
		return {0};
	}
	int status = 0;
	for (; argv[at] != nullptr; ++at) {
		const std::string_view name{argv[at]};
		if (!state.is_array(name) || state.is_hash(name))
			continue;
		// With gaps (#349) up to the highest index, as the splice fills them.
		const auto have = static_cast<uint64_t>(state.element_index(name, -1) + 1);
		if (static_cast<uint64_t>(count) > have) {
			status = 1;
			(void)too_many();
			continue;
		}
		if (count == 0)
			continue;
		const auto n = static_cast<int64_t>(have);
		if (!(pop ? state.splice(name, n - count + 1, n, {}) : state.splice(name, 1, count, {})))
			status = 1;
	}
	return {status, control_flow::normal, 1, failure_kind::operational};
}

builtin_result builtin_shift(shell_state& state, char** argv) {
	if (zsh_reads_status_as_math(state))
		return zsh_shift(state, argv);
	// `shift` IS THE SIXTH UTILITY OF THE `first_operand` SHAPE and was reading
	// argv[1] directly, which is two defects in one line. `shift notanumber` went
	// through std::atoi as 0 and shifted NOTHING while reporting success; and
	// `shift -- 2` sent the separator itself to atoi, got 0, and did the same -
	// where POSIX XCU 1.4 discards a leading `--` for any utility that takes
	// operands and no options (#44's precedent, and shift-p.tst's 'separator
	// preceding operand', which bash, zsh and ksh all pass).
	const size_t operand = first_operand(argv);
	size_t count = 1;
	if (argv[operand] != nullptr) {
		if (bash_refuses_count(state, "shift", argv + operand)) [[unlikely]]
			return kBashDiscards;
		// A shift count is a POSITIVE decimal integer, so the `shift_count` row takes
		// no sign: `shift -1` is a malformed operand rather than a negative count,
		// which is dash's reading and bash's and zsh's alike. Refused rather than
		// clamped, because a count is not an index into anything - there is nothing
		// for a saturated one to land on that `can't shift that many` does not
		// already say better.
		const numeric_result parsed =
			parse_integer(argv[operand], numeric_site::shift_count);
		if (parsed.status != numeric_parse::ok) {
			if (argv[operand][0] == '-' && state.current_emulation().shell == emulation::bash &&
			    is_unsigned_integer(argv[operand] + 1)) {
				report("shift: %s: shift count out of range", argv[operand]);
				return {1, control_flow::normal, 1, failure_kind::operational};
			}
			return {report_bad_number(state, "shift", argv[operand], parsed.status)};
		}
		count = static_cast<size_t>(parsed.value);
	}
	if (!state.shift_positional(count)) {
		// bash fails without a word, unless shopt's shift_verbose asks for one.
		if (state.current_emulation().shell == emulation::bash) {
			if ((state.opts().shopts & shopt::kShiftVerbose) != 0)
				report("shift: %s: shift count out of range",
				       argv[operand] != nullptr ? argv[operand] : "1");
			return {1, control_flow::normal, 1, failure_kind::operational};
		}
		report("shift: can't shift that many");
		// TWO, the same as the operand that would not parse above it (#73).
		//
		// lesh was the only shell of the four surveyed that gave two different
		// answers to "shift refused": 1 here and 2 there. dash answers 2 for both and
		// bash 1 for both, and nothing separated the two cases here - #63 routed them
		// through the one numeric parser, so the split was a leftover rather than a
		// reading of anything.
		//
		// 2 and not 1, on three counts that agree. ADR-0001 makes dash authoritative
		// for the POSIX floor and dash says 2. Both refusals are already FATAL to a
		// non-interactive shell - `failure_kind::usage`, POSIX XCU 2.8.1's utility
		// syntax error row - so this number is the status the SHELL DIES WITH, and it
		// is the one `shift abc`, `set -Z` and `export 1bad=x` already die with.
		// Taking bash's 1 would have meant taking its non-fatality too, or leaving a
		// shell that exits with the status of a command that merely failed.
		return {2};
	}
	return {0};
}

// How many levels `break` or `continue` unwinds. False when the operand was not a
// positive decimal integer, having reported it.
//
// POSIX XCU: n "shall be a positive decimal integer". `break 0` went through
// std::atoi and asked to unwind ZERO levels, which consume_loop_flow reads as
// "already arrived" - so the break VANISHED and the loop carried on to the
// commands after it. A break that silently does nothing is the
// stub-that-succeeds failure #24's resolution warned about, and break-p.tst's
// 'zero operand' is the assertion for it. dash writes `Illegal number: 0` and
// exits 2; being a special builtin, so does this.
//
// The digits are checked before the value rather than after: `break -1` and
// `break x` both reach atoi as something <= 0, and a NEGATIVE level would make
// consume_loop_flow's `--_flow_level <= 0` true at the first loop and leave the
// operand indistinguishable from 1.
//
// zsh's words under zshdiagnostics, `(eval):break:2: argument is not positive: 0`.
bool read_flow_level(const shell_state& state, std::string_view name, char* const* argv,
                     int& level) {
	const size_t operand = first_operand(argv);
	if (argv[operand] == nullptr)
		return true;  // no operand: the default of one stands
	const std::string_view text{argv[operand]};
	const numeric_result parsed = parse_integer(text, numeric_site::loop_flow_level);
	// CLAMPED rather than wrapped, and that is this site's policy: `break 99999999999999`
	// means out of every loop there is, which is what any level past the nesting
	// depth already means ('breaking much more than actual nest level'). Wrapping
	// could land on zero and turn the break back into the no-op this function
	// exists to refuse.
	//
	// A NON-NUMBER READS AS ZERO so it meets the same refusal an explicit `break 0`
	// does: both ask to unwind no levels at all, and one message for the two is
	// what the comment above promises. The `loop_flow_level` row takes no sign,
	// which is what keeps `break -1` on this side of the line rather than letting
	// it through as a negative level.
	const int64_t value =
		parsed.status == numeric_parse::not_a_number ? 0 : parsed.value;
	if (value == 0) {
		// zsh names the number it read, which is 0 for anything not one.
		if (state.opts().on(zsh_opt::opt::zshdiagnostics)) {
			const bool negative =
			    text.size() > 1 && text[0] == '-' && text[1] != '0' &&
			    text.find_first_not_of("0123456789", 1) == std::string_view::npos;
			const std::string_view shown = negative ? text : std::string_view{"0"};
			report_zsh(name, "argument is not positive: %.*s", static_cast<int>(shown.size()),
			           shown.data());
		} else {
			report(state.current_emulation().shell == emulation::sh
			           ? "%.*s: Illegal number: %.*s"
			           : "%.*s: %.*s: not a positive integer",
			       static_cast<int>(name.size()), name.data(),
			       static_cast<int>(text.size()), text.data());
		}
		return false;
	}
	level = static_cast<int>(value);
	return true;
}

// A level `break` or `continue` refused: 2, as for any other builtin's usage
// error, and what dash answers. Both are SPECIAL, so try_run_builtin turns the
// non-zero status into an exit for a non-interactive shell - which is what dash
// does too. zsh makes it its error abort instead, status 1: the loop and the
// rest of the `eval` are abandoned and the shell goes on.
builtin_result refused_flow_level(const shell_state& state, const char* operand) {
	if (state.opts().on(zsh_opt::opt::zshdiagnostics) && state.opts().on(zsh_opt::opt::errorabort))
		return {1, control_flow::exit_shell, 1, failure_kind::aborts};
	// bash: out of every loop with 1 for a number, and for anything else out of
	// the shell with 2.
	if (state.current_emulation().shell == emulation::bash)
		return is_unsigned_integer(operand[0] == '-' ? operand + 1 : operand)
		           ? builtin_result{1, control_flow::break_loop, INT_MAX}
		           : builtin_result{2, control_flow::exit_shell};
	return {2};
}

builtin_result builtin_break(shell_state& state, char** argv) {
	int level = 1;
	if (argv[1] != nullptr && zsh_refuses_count(state, "break", argv + first_operand(argv), 0, 1))
		return kZshRefused;
	if (argv[1] != nullptr && bash_refuses_count(state, "break", argv + first_operand(argv)))
		[[unlikely]]
		return kBashDiscards;
	if (!read_flow_level(state, "break", argv, level))
		return refused_flow_level(state, argv[first_operand(argv)]);
	return {0, control_flow::break_loop, level};
}

builtin_result builtin_continue(shell_state& state, char** argv) {
	int level = 1;
	if (argv[1] != nullptr && zsh_refuses_count(state, "continue", argv + first_operand(argv), 0, 1))
		return kZshRefused;
	if (argv[1] != nullptr && bash_refuses_count(state, "continue", argv + first_operand(argv)))
		[[unlikely]]
		return kBashDiscards;
	if (!read_flow_level(state, "continue", argv, level))
		return refused_flow_level(state, argv[first_operand(argv)]);
	return {0, control_flow::continue_loop, level};
}

builtin_result builtin_return(shell_state& state, char** argv) {
	// bash's has to have something to return from.
	if (state.current_emulation().shell == emulation::bash && state.scope_level() == 0 &&
	    state.dot_depth() == 0) [[unlikely]] {
		report("return: can only `return' from a function or sourced script");
		return {2, control_flow::normal, 1, failure_kind::operational};
	}
	state.status_before_return() = state.last_status();
	const size_t operand = first_operand(argv);
	// The same rule `exit` follows, and for the same reason: POSIX gives both the
	// status of the last command executed, and inside a TRAP ACTION "the last
	// command" is the one that ran immediately before the action. So
	// `fn() { true; return; }` called from a trap reports the status the trap
	// interrupted rather than `true`'s - return-p.tst's 'default exit status in
	// function in trap', which expects 19 and not 0.
	//
	// DIVERGENCE FROM dash, recorded in ADR-0001: dash, bash and zsh all report
	// the body's own last command here, while all four of the equivalent `exit`
	// cases in exit-p.tst agree with the conformance suite - and dash itself
	// applies the rule to `exit`. A shell whose `exit` and `return` answer the same
	// question differently would be the real defect.
	if (argv[operand] == nullptr)
		return {status_without_operand(state),
		        control_flow::return_from};
	if (zsh_refuses_count(state, "return", argv + operand, 0, 1))
		return kZshRefused;
	const bool bash = state.current_emulation().shell == emulation::bash;
	if (bash && bash_refuses_count(state, "return", argv + operand)) [[unlikely]]
		return kBashDiscards;

	// `return 99999999999999999999` REPORTED -1 through std::atoi, which is not a
	// status any shell can produce and not a number atoi is defined on. Refused
	// now, as dash refuses it, at 2 (#63).
	//
	// A status that FITS is passed through unchanged, negative or over 255 alike:
	// `return 300` is 300 and `return -1` is -1 here, which is what dash and zsh
	// both answer; bash masks both to a byte, and so does its preset (#469).
	const numeric_result parsed = parse_integer(status_operand(state, argv[operand]),
	                                            numeric_site::return_status);
	if (parsed.status != numeric_parse::ok || negative_in_sh(state, parsed.value)) {
		if (zsh_reads_status_as_math(state))
			return {zsh_status_operand(state, argv[operand]), control_flow::return_from};
		// bash returns all the same.
		return {report_bad_number(state, "return", argv[operand], parsed.status),
		        bash ? control_flow::return_from : control_flow::normal};
	}
	// zsh evaluates the operand, so it is a math function's answer (#444).
	if ((state.recorded_mode() & arith_calls) != 0) [[unlikely]]
		note_math_value(parsed.value);
	return {static_cast<int>(bash ? parsed.value & 0xff : parsed.value), control_flow::return_from};
}

// The handler table. Names, kinds and the executor's share of the work all live
// in kBuiltinTable (runtime/builtins.h); this table carries only the functions,
// and the static_assert below is what keeps the two from drifting.
//
// `options` is the builtin's spec, for `help` (#148): the rows the parse reads
// are the rows `args::write_usage` formats, so the usage is the parse's own. A
// builtin with no spec leaves it empty and carries a synopsis in its registry
// row instead; `every_builtin_has_help` below holds the two to exactly one.
struct entry {
	std::string_view name;
	builtin_result (*fn)(shell_state&, char**);
	std::span<const args::option> options = {};
};

// Defined after the table it reads.
builtin_result builtin_help(shell_state& state, char** argv);
builtin_result builtin_enable(shell_state& state, char** argv);

constexpr entry kBuiltins[] = {
	{"true", builtin_true},   {"false", builtin_false}, {"echo", builtin_echo},
	{"pwd", builtin_pwd, kPwd.view()},     {"cd", builtin_cd, kCd.view()},
	{"pushd", builtin_pushd}, {"popd", builtin_popd}, {"dirs", builtin_dirs},
	{":", builtin_colon},
	{"exit", builtin_exit},   {"export", builtin_export, kDeclaration.view()},
	{"unset", builtin_unset, kUnset.view()},
	{"set", builtin_set, kSet.view()},     {"break", builtin_break},
	{"continue", builtin_continue},
	{"return", builtin_return}, {"shift", builtin_shift},
	{"alias", builtin_alias}, {"unalias", builtin_unalias, kUnalias.view()},
	{"unfunction", builtin_unhash}, {"builtin", builtin_builtin},
	{"bind", builtin_bind, kBind.view()}, {"prompt", builtin_prompt, kPrompt.view()},
	{"leshper", builtin_leshper}, {"bindkey", builtin_bindkey}, {"zle", builtin_zle},
	{"read", builtin_read, kRead.view()}, {"getln", builtin_read}, {"pushln", builtin_pushln},
	{"times", builtin_times},
	{"trap", builtin_trap, kTrap.view()}, {"kill", builtin_kill, kKill.view()},
	{"getopts", builtin_getopts},
	{"readonly", builtin_readonly, kDeclaration.view()},
	{"test", builtin_test}, {"[", builtin_test},
	{"help", builtin_help},
	{"hash", utility::hash}, {"unhash", builtin_unhash},
	{"rehash", zsh_hash_builtin}, {"zcompile", builtin_zcompile},
	{"disable", builtin_disable}, {"zmodload", builtin_zmodload}, {"zstyle", builtin_zstyle},
	{"zparseopts", builtin_zparseopts}, {"zformat", builtin_zformat},
	{"sched", builtin_sched}, {"strftime", builtin_strftime}, {"zstat", builtin_zstat}, {"stat", builtin_zstat},
	{"syserror", builtin_syserror}, {"sysread", builtin_sysread}, {"syswrite", builtin_syswrite},
	{"sysopen", builtin_sysopen}, {"sysseek", builtin_sysseek}, {"zsystem", builtin_zsystem},
	{"echoti", builtin_echoti}, {"echotc", builtin_echotc}, {"vared", builtin_vared},
	{"compctl", builtin_compctl}, {"zselect", builtin_zselect}, {"private", builtin_typeset},
	{"pcre_compile", builtin_pcre}, {"pcre_match", builtin_pcre}, {"pcre_study", builtin_pcre},
	{"type", utility::type},
	{"ulimit", utility::ulimit}, {"umask", utility::umask},
	{"print", builtin_print}, {"printf", builtin_printf},
	{"typeset", builtin_typeset}, {"declare", builtin_typeset},
	{"local", builtin_typeset}, {"integer", builtin_typeset},
	{"float", builtin_typeset}, {"let", builtin_let},
	{"shopt", builtin_shopt},
	{"caller", builtin_caller}, {"enable", builtin_enable}, {"suspend", builtin_suspend},
	{"complete", builtin_complete}, {"compgen", builtin_compgen}, {"compopt", builtin_compopt},
	{"history", builtin_history}, {"limit", builtin_limit}, {"unlimit", builtin_limit},
	{"ttyctl", builtin_ttyctl}, {"bye", builtin_leave}, {"logout", builtin_leave},
	{"chdir", builtin_cd, kCd.view()},
	{"setopt", builtin_setopt}, {"unsetopt", builtin_unsetopt},
	{"whence", builtin_whence}, {"which", builtin_whence},
	{"where", builtin_whence},
	{"sound", builtin_sound}, {"path", builtin_path}, {"abbr", builtin_abbr},
};

constexpr bool has_handler(std::string_view name) {
	for (const auto& b : kBuiltins)
		if (b.name == name)
			return true;
	return false;
}

constexpr bool in_registry(std::string_view name) {
	for (const auto& d : kBuiltinTable)
		if (d.name == name)
			return true;
	return false;
}

// THE GUARD, and the deliverable of #35.
//
// Before this, classification lived in shell_state.cpp over two name lists and the
// handlers lived here, with nothing relating them. `test` and `readonly` were in
// the first and not the second, so the command search stopped at "this is a
// builtin" and never reached PATH, the dispatch returned false, and the executor
// discarded it: `test 1 = 2; echo $?` printed 0 and `readonly OPTIND` did nothing
// at all. A unit test diffing the tables would have caught it the day `test` was
// classified; a static_assert cannot even be skipped by not running the tests.
//
// The check is both directions, because each direction is a different bug: a
// registry name with no handler is a command that silently succeeds, and a handler
// with no registry entry is a builtin the search order never reaches.
constexpr bool registry_agrees_with_handlers() {
	for (const auto& d : kBuiltinTable)
		if ((d.home == builtin_home::table) != has_handler(d.name))
			return false;
	for (const auto& b : kBuiltins)
		if (!in_registry(b.name))
			return false;
	return true;
}

static_assert(registry_agrees_with_handlers(),
              "kBuiltinTable and kBuiltins disagree: every registry entry with "
              "builtin_home::table needs a handler here, every handler needs a "
              "registry entry, and a name the executor implements must be marked "
              "builtin_home::executor. See issue #35.");

constexpr const entry* handler_of(std::string_view name) {
	for (const auto& b : kBuiltins)
		if (b.name == name)
			return &b;
	return nullptr;
}

// EVERY BUILTIN HAS EXACTLY ONE HELP (#148): a synopsis in its registry row, or a
// spec in its handler row - never neither, which would make `help NAME` answer
// nothing for a name it lists, and never both, which would leave a reader to
// guess which one `help` writes and the other to drift.
constexpr bool every_builtin_has_help() {
	for (const auto& d : kBuiltinTable) {
		const entry* handler = handler_of(d.name);
		const bool has_spec = handler != nullptr && !handler->options.empty();
		if (d.synopsis.empty() == !has_spec)
			return false;
	}
	return true;
}

static_assert(every_builtin_has_help(),
              "every kBuiltinTable name needs exactly one of a synopsis in its "
              "registry row or a spec in its kBuiltins row. See issue #148.");

// --- THE NAME INDEX (#321) ----------------------------------------------------
//
// Every command name the executor sees is asked "is this a builtin?", most of
// them several times, and most of them are not: an external command misses the
// registry. A scan cost one comparison per row, so every builtin added (emulate,
// typeset, setopt...) taxed every external command. This is a perfect hash built
// at compile time from the same table, so a lookup is one multiply, one byte read
// and at most one string compare however many rows there are, and adding a
// builtin is still one registry row: the index rebuilds itself.
//
// The key is the name packed into one 64-bit word (a name longer than eight
// bytes folds its tail in), hashed by multiply-shift with a seed
// searched for at compile time until no two names share a slot. A name longer
// than any builtin is refused before it is hashed.

constexpr std::uint8_t kNoBuiltin = 0xff;
static_assert(kBuiltinTable.size() < kNoBuiltin, "the name index stores rows as bytes");

constexpr std::size_t kLongestBuiltinName = [] {
	std::size_t longest = 0;
	for (const auto& d : kBuiltinTable)
		longest = std::max(longest, d.name.size());
	return longest;
}();

constexpr std::uint64_t name_word(std::string_view name) noexcept {
	std::uint64_t word = 0;
	// A name past eight bytes folds its tail into the word; the lookup compares
	// the whole name, so a fold that collides with another name only misses.
	for (std::size_t i = 0; i < name.size(); ++i)
		word ^= std::uint64_t{static_cast<unsigned char>(name[i])} << (8 * (i % 8));
	return word;
}

constexpr std::size_t name_slot(std::uint64_t word, std::uint64_t seed, unsigned bits) noexcept {
	return static_cast<std::size_t>((word * seed) >> (64 - bits));
}

// The seed search. Seeds come from splitmix64 so the result is the same on every
// build; a table of 2^bits slots is tried with a bounded number of seeds before
// it doubles, so a growing registry costs bytes, never a broken build.
struct name_seed {
	std::uint64_t seed = 0;
	unsigned bits = 0;
};

constexpr name_seed find_name_seed() {
	// The words once: the search is bounded by the compiler's step limit too.
	std::array<std::uint64_t, kBuiltinTable.size()> words{};
	for (std::size_t row = 0; row < words.size(); ++row)
		words[row] = name_word(kBuiltinTable[row].name);
	for (unsigned bits = 9; bits <= 14; ++bits) {
		std::uint64_t state = 0;
		for (int attempt = 0; attempt < 512; ++attempt) {
			state += 0x9e3779b97f4a7c15ULL;
			std::uint64_t z = state;
			z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
			z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
			const std::uint64_t seed = (z ^ (z >> 31)) | 1;
			std::array<std::uint64_t, (std::size_t{1} << 14) / 64> taken{};
			bool perfect = true;
			for (const std::uint64_t word : words) {
				const std::size_t slot = name_slot(word, seed, bits);
				const std::uint64_t bit = std::uint64_t{1} << (slot % 64);
				if ((taken[slot / 64] & bit) != 0) {
					perfect = false;
					break;
				}
				taken[slot / 64] |= bit;
			}
			if (perfect)
				return {seed, bits};
		}
	}
	return {};
}

constexpr name_seed kNameSeed = find_name_seed();
static_assert(kNameSeed.seed != 0, "no perfect hash found for kBuiltinTable's names");

constexpr auto kNameSlots = [] {
	std::array<std::uint8_t, std::size_t{1} << kNameSeed.bits> slots{};
	slots.fill(kNoBuiltin);
	for (std::size_t row = 0; row < kBuiltinTable.size(); ++row)
		slots[name_slot(name_word(kBuiltinTable[row].name), kNameSeed.seed,
		                kNameSeed.bits)] = static_cast<std::uint8_t>(row);
	return slots;
}();

// Registry row -> kBuiltins row, kNoBuiltin for a name the executor implements.
constexpr auto kHandlerRow = [] {
	std::array<std::uint8_t, kBuiltinTable.size()> rows{};
	rows.fill(kNoBuiltin);
	for (std::size_t row = 0; row < kBuiltinTable.size(); ++row)
		for (std::size_t b = 0; b < std::size(kBuiltins); ++b)
			if (kBuiltins[b].name == kBuiltinTable[row].name)
				rows[row] = static_cast<std::uint8_t>(b);
	return rows;
}();
static_assert(std::size(kBuiltins) < kNoBuiltin, "the handler index stores rows as bytes");
static_assert(kNoBuiltin == builtin_lookup::kNoHandler);

// Registry row -> which executor builtin it is (#326), so the executor switches
// on a value instead of comparing the name against each of its own.
constexpr executor_builtin executor_builtin_named(std::string_view name) noexcept {
	if (name == "exec") return executor_builtin::exec;
	if (name == "command") return executor_builtin::command;
	if (name == "eval") return executor_builtin::eval;
	if (name == "." || name == "source") return executor_builtin::dot;
	if (name == "wait") return executor_builtin::wait;
	if (name == "mapfile" || name == "readarray") return executor_builtin::mapfile;
	if (name == "zregexparse") return executor_builtin::zregexparse;
	if (name == "zpty") return executor_builtin::zpty;
	if (name == "disown") return executor_builtin::disown;
	if (name == "jobs") return executor_builtin::jobs;
	if (name == "fg") return executor_builtin::fg;
	if (name == "bg") return executor_builtin::bg;
	if (name == "fc" || name == "r") return executor_builtin::fc;
	if (name == "emulate") return executor_builtin::emulate;
	if (name == "autoload") return executor_builtin::autoload;
	if (name == "functions") return executor_builtin::functions;
	return executor_builtin::none;
}
constexpr auto kExecutorRow = [] {
	std::array<executor_builtin, kBuiltinTable.size()> rows{};
	for (std::size_t row = 0; row < kBuiltinTable.size(); ++row)
		rows[row] = kBuiltinTable[row].home == builtin_home::executor
			? executor_builtin_named(kBuiltinTable[row].name)
			: executor_builtin::none;
	return rows;
}();
// Every row the registry gives the executor is one the executor knows by
// value, and every other row has a handler here: nothing falls between.
constexpr bool every_row_dispatches() {
	for (std::size_t row = 0; row < kBuiltinTable.size(); ++row) {
		const bool executor = kBuiltinTable[row].home == builtin_home::executor;
		if (executor && kExecutorRow[row] == executor_builtin::none)
			return false;
		if (!executor && kHandlerRow[row] == kNoBuiltin)
			return false;
	}
	return true;
}
static_assert(every_row_dispatches(), "a registry row reaches neither the executor nor a handler");

// The one core lookup: the registry row for this name, or null.
[[nodiscard]] constexpr const builtin_descriptor* find_core(std::string_view name) noexcept {
	if (name.empty() || name.size() > kLongestBuiltinName)
		return nullptr;
	const std::uint8_t row =
		kNameSlots[name_slot(name_word(name), kNameSeed.seed, kNameSeed.bits)];
	if (row == kNoBuiltin || kBuiltinTable[row].name != name)
		return nullptr;
	return &kBuiltinTable[row];
}

// The handler a core name dispatches to, or null - an executor builtin or no
// builtin at all.
[[nodiscard]] const entry* find_handler(std::string_view name) noexcept {
	const builtin_descriptor* core = find_core(name);
	if (core == nullptr)
		return nullptr;
	const std::uint8_t row = kHandlerRow[static_cast<std::size_t>(core - kBuiltinTable.data())];
	return row == kNoBuiltin ? nullptr : &kBuiltins[row];
}

constexpr bool index_finds_every_name() {
	for (const auto& d : kBuiltinTable)
		if (find_core(d.name) != &d)
			return false;
	return true;
}
static_assert(index_finds_every_name(), "the name index lost a kBuiltinTable row");

// zsh's `unfunction`, `unhash` (#444) and `disable` (#347) are builtins only
// where zsh's grammar is: under the sh and bash presets the names are not
// found, as dash and bash have it. `enable` is zsh's and bash's, each with its
// own letters, and bash's own (#469), `shopt` first, are builtins in its
// preset alone. `builtin` stays in every preset; bash has it. `path` (#502) and
// `abbr` (#383) are the lesh preset's: elsewhere the name is a program's, or no command.
constexpr const builtin_descriptor* kFirstOfSome =
	kBuiltinTable.data() + kBuiltinTable.size() - kBashBuiltins - kSharedBuiltins - kZshBuiltins -
	kLeshBuiltins;
constexpr const builtin_descriptor* kFirstOfZsh = kFirstOfSome + kLeshBuiltins;
constexpr const builtin_descriptor* kEnable = kFirstOfZsh + kZshBuiltins;
constexpr const builtin_descriptor* kFirstOfModules = kEnable - kModuleBuiltins;
static_assert(find_core("zstyle") == kFirstOfModules);
static_assert(find_core("abbr") == kFirstOfSome && find_core("path") == kFirstOfSome + 1 &&
              find_core("unfunction") == kFirstOfZsh &&
              find_core("enable") == kEnable && find_core("history") == kEnable + 1 && find_core("shopt") == kEnable + kSharedBuiltins);

[[nodiscard, gnu::cold, gnu::noinline]] bool gate_opens(const shell_state& state,
                                                       const builtin_descriptor* core) noexcept {
	if (state.builtin_disabled(static_cast<size_t>(core - kBuiltinTable.data()))) {
		// zsh's reserved word of the name stays, until `disable -r` takes it.
		static constexpr std::string_view kWords[] = {"declare", "export", "float",   "integer",
		                                              "local",   "readonly", "typeset"};
		return state.like_zsh() && std::ranges::find(kWords, core->name) != std::end(kWords) &&
		       !state.reserved_word_disabled(core->name);
	}
	if (core < kFirstOfSome)
		return true;
	const emulation shell = state.current_emulation().shell;
	if (core < kFirstOfZsh)
		return shell == emulation::lesh;
	if (core >= kEnable && core < kEnable + kSharedBuiltins)
		return shell != emulation::sh;
	if (core > kEnable)
		return shell == emulation::bash;
	if (shell == emulation::sh)  // dash has it too
		return core->name == "chdir";
	return shell != emulation::bash &&
	       (core < kFirstOfModules || state.module_has('b', core->name));
}

// find_core as `state`'s preset sees the table. One compare on a found row:
// the state's bound is kFirstOfSome's row until `disable` (#347) or bash's
// `enable -n` (#469) takes a name away,
// and the start of the table from then on.
[[nodiscard]] const builtin_descriptor* find_core(const shell_state& state,
                                                  std::string_view name) noexcept {
	const builtin_descriptor* core = find_core(name);
	if (core == nullptr)
		return nullptr;
	// By row: the name index gave it, and a pointer would be divided back.
	const auto row = static_cast<std::size_t>(core - kBuiltinTable.data());
	if (row >= state.gated_builtins() && !gate_opens(state, core)) [[unlikely]]
		return nullptr;
	return core;
}

// Bash's own table: without the rows only zsh's grammar has.
[[nodiscard]] bool bash_has(const builtin_descriptor* d) noexcept {
	return d != nullptr && (d < kFirstOfSome || d >= kEnable);
}

// bash's `enable` (#469). The names are listed in its order, the byte order,
// a disabled one with -n. A builtin loaded from a file is not something lesh
// has, so -f and -d are refused as a bash built without them refuses them.
// zsh's is the other half of `disable`, over the same bits.
builtin_result builtin_enable(shell_state& state, char** argv) {
	if (state.current_emulation().shell != emulation::bash)
		return builtin_disable(state, argv);
	bool all = false, off = false, print = false, special = false;
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			switch (*c) {
				case 'a': all = true; break;
				case 'n': off = true; break;
				case 'p': print = true; break;
				case 's': special = true; break;
				case 'd':
				case 'f': report("enable: dynamic loading not available"); return {2};
				default: report("enable: -%c: invalid option", *c); return {2};
			}
		}
	}
	const auto row_of = [](const builtin_descriptor& d) {
		return static_cast<size_t>(&d - kBuiltinTable.data());
	};
	if (*at == nullptr || print) {
		tl::vector<const builtin_descriptor*> rows;
		for (const auto& d : kBuiltinTable)
			if (bash_has(&d) && (!special || d.kind == builtin_kind::special) &&
			    (all || state.builtin_disabled(row_of(d)) == off))
				rows.push_back(&d);
		std::sort(rows.begin(), rows.end(), [](const auto* a, const auto* b) { return a->name < b->name; });
		output_sink out{state.captured_output()};
		for (const builtin_descriptor* const d : rows) {
			out.put(state.builtin_disabled(row_of(*d)) ? "enable -n " : "enable ");
			out.put(d->name);
			out.put('\n');
		}
		return {0};
	}
	int status = 0;
	for (; *at != nullptr; ++at) {
		const builtin_descriptor* const d = find_core(*at);
		if (!bash_has(d)) {
			report("enable: %s: not a shell builtin", *at);
			status = 1;
			continue;
		}
		state.disable_builtin(row_of(*d), off);
	}
	return {status};
}

// `help` writes to standard output through stdio, as every other builtin here
// does, so its text interleaves with theirs in the order it was written.
void write_stdout(void*, std::string_view text) {
	std::fwrite(text.data(), 1, text.size(), stdout);
}

// `help` has no options beyond `--`, and the table says so: a zero-row spec
// refuses every other option word, which is what bash's `help -x` does too.
struct help_opts {};
constexpr auto kHelp = args::spec<help_opts>();

// `help [name...]` (#148), bash's `help` kept small.
//
// NO OPERAND lists the builtins THIS shell has now: the core registry, and
// leshnici's extension table only while `set -o leshnici` is on - the same gate
// `classify_builtin(state, name)` reads, so `help` never lists a name the
// command search would send to PATH.
//
// A NAME writes that builtin's usage: `args::write_usage` over its own spec, or
// its registry row's synopsis when #155 left it outside the parser. An unknown
// name is reported and the rest are still answered; the status is 1 if any was.
builtin_result builtin_help(shell_state& state, char** argv) {
	const auto parsed = args::parse(kHelp, argv);
	if (parsed.err)
		return {report_option_error("help", parsed.err)};
	const bool extensions = state.extension_builtins_enabled();

	if (*parsed.rest == nullptr) {
		tl::vector<std::string_view> names;
		names.reserve(kBuiltinTable.size() + state.extension_builtins().size());
		for (const auto& d : kBuiltinTable)
			if (find_core(state, d.name) != nullptr)
				names.push_back(d.name);
		if (extensions)
			for (const extension_builtin& one : state.extension_builtins())
				names.push_back(one.name);
		std::sort(names.begin(), names.end());
		for (const std::string_view name : names) {
			std::fwrite(name.data(), 1, name.size(), stdout);
			std::fputc('\n', stdout);
		}
		return {0};
	}

	const args::sink out{write_stdout, nullptr};
	int status = 0;
	for (char** at = parsed.rest; *at != nullptr; ++at) {
		const std::string_view name{*at};
		const builtin_descriptor* core = find_core(state, name);
		if (core != nullptr) {
			if (!core->synopsis.empty()) {
				out("usage: ");
				out(core->synopsis);
				out("\n");
			} else {
				args::write_usage(out, name, handler_of(name)->options);
			}
			continue;
		}
		const extension_builtin* found = nullptr;
		if (extensions)
			for (const extension_builtin& one : state.extension_builtins())
				if (one.name == name)
					found = &one;
		if (found != nullptr) {
			if (found->usage != nullptr) {
				found->usage(out);
			} else if (found->abi_help != nullptr
			           && found->abi_help(&state.builtin_context_for_call(), name.data(), name.size(),
			                              found->help_userdata) == LESH_OK) {
				// A registered builtin's own help (#422): a Lua builtin's spec.
			} else {
				out("usage: ");
				out(name);
				out("\n");
			}
			continue;
		}
		report("help: no help topics match '%.*s'", static_cast<int>(name.size()),
		       name.data());
		status = 1;
	}
	return {status};
}

} // namespace

std::span<const leshper_command> leshper_commands() noexcept { return kLeshperCommands; }

// The one seam between the shell's `bind` and leshper's keymap registry.
//
// The POINTER lives on `shell_state` since #134 (see set_binding_console there);
// what is left here is the out-of-line destructor every polymorphic base needs a
// home for. It is deliberately NOT an owner: the interactive wiring site owns the
// editing context and lends this view of it, so ADR-0007's "everything has an
// owner that frees it" is answered on the other side of the boundary. The
// registry itself is reached from `state` and is owned there (spec §6.4).
binding_console::~binding_console() = default;

// And the prompt's, on the same terms (#157, §6.10). It stood alone here while
// the seam had no caller; `builtin_prompt` above is that caller now, and the
// arrangement did not have to move to get one - which was the argument for
// installing the console the day the session started rather than the day
// something asked it a question. The ABI verbs still reach the engine through
// the registry rather than through here, and the two doors stay unlayered.
prompt_console::~prompt_console() = default;

// And the editor's (#186): the third console, with the one question about names
// that has to be answered before anything reaches it.
editor_console::~editor_console() = default;

editor_console::widget_facts editor_console::facts() { return {}; }
void editor_console::set_region(std::size_t, bool) {}
void editor_console::set_cut(std::string_view) {}
editor_console::outcome editor_console::run_action(std::string_view action,
                                                   std::optional<std::uint32_t>) {
	return queue_action(action);
}
bool editor_console::use_keymap(std::string_view) { return false; }
void editor_console::type(std::string_view) {}
void editor_console::show_message(std::string_view) {}
void editor_console::redisplay(std::string_view) {}
void binding_console::bound_by_name(std::string_view, std::string_view, std::string_view) {}
std::string_view editor_console::paste() { return {}; }
bool editor_console::next_typed(tl::string&) { return false; }
void editor_console::reset_prompt() {}
void editor_console::make_room() {}
editor_console::edited editor_console::edit_value(tl::small_string&, std::string_view,
                                                  std::string_view, std::string_view, bool) {
	return edited::unavailable;
}
struct history_console::added {
	struct line {
		tl::string text;
		uint64_t when;
	};
	tl::vector<line> lines;
	size_t running = SIZE_MAX;  // run_typed's
	LESH_TL_CLASS_HEAP
};
history_console::~history_console() { delete _added; }
void history_console::for_each_record_newest_first(tl::function_ref<bool(const record&)> fn) const {
	for (size_t i = _added == nullptr ? 0 : _added->lines.size(); i-- != 0;)
		if (i != _added->running && !fn({_added->lines[i].text.view(), _added->lines[i].when}))
			return;
}
std::string_view history_console::current() const {
	return _added == nullptr || _added->running >= _added->lines.size()
	           ? std::string_view{}
	           : _added->lines[_added->running].text.view();
}
void history_console::run_typed(std::string_view line) {
	if (_added == nullptr)
		_added = new added;
	_added->running = SIZE_MAX;
	if (line.empty())
		return;
	_added->running = _added->lines.size();
	history_console::append(line);
}
void history_console::append(std::string_view line) {
	if (_added == nullptr)
		_added = new added;
	_added->lines.push_back({tl::string{line}, static_cast<uint64_t>(std::time(nullptr))});
}
void history_console::for_each_event_newest_first(
	lesh::tl::function_ref<bool(std::string_view)>) const {}
void history_console::replace_current(std::string_view) {}

// And the visited directories' (#251).
directory_console::~directory_console() = default;
lua_console::~lua_console() = default;

bool editor_console::variable_named(std::string_view name, variable& out) noexcept {
	// By length first: this runs on every variable read and write of an
	// interactive shell, and nearly every name is neither six nor seven bytes
	// of these four.
	if (name.size() == 6) {
		if (name == "BUFFER") {
			out = variable::buffer;
			return true;
		}
		if (name == "CURSOR") {
			out = variable::cursor;
			return true;
		}
		return false;
	}
	if (name.size() == 7 && name.substr(1) == "BUFFER") {
		if (name[0] == 'L') {
			out = variable::lbuffer;
			return true;
		}
		if (name[0] == 'R') {
			out = variable::rbuffer;
			return true;
		}
	}
	return false;
}

int report_bad_number(const shell_state& state, std::string_view builtin,
                      std::string_view operand, numeric_parse why) {
	const emulation shell = state.current_emulation().shell;
	if (shell == emulation::sh || shell == emulation::bash) {  // dash's words, or bash's
		report(shell == emulation::sh ? "%.*s: Illegal number: %.*s"
		                              : "%.*s: %.*s: numeric argument required",
		       static_cast<int>(builtin.size()), builtin.data(),
		       static_cast<int>(operand.size()), operand.data());
		return 2;
	}
	// The two failures are named apart because they are different mistakes to
	// make: `exit 3x` is a typo in the operand and `exit 99999999999999999999`
	// is a number the shell cannot hold.
	report("%.*s: %.*s: %s",
	       static_cast<int>(builtin.size()), builtin.data(),
	       static_cast<int>(operand.size()), operand.data(),
	       why == numeric_parse::out_of_range ? "number out of range"
	                                          : "not a number");
	return 2;
}

void print_alias(const shell_state& state, std::string_view name, std::string_view value) {
	const emulation shell = state.current_emulation().shell;
	listing_sink out;
	if (shell == emulation::bash && (state.opts().shopts & shopt::kPosix) == 0)
		out.put("alias ");
	out.put(name);
	out.put('=');
	if (shell == emulation::zsh || shell == emulation::lesh)
		put_zsh_quoted(out, value);
	else
		put_single_quoted(out, value);
	out.put('\n');
}

builtin_kind classify_builtin(std::string_view name) noexcept {
	const builtin_descriptor* core = find_core(name);
	return core != nullptr ? core->kind : builtin_kind::none;
}

bool builtin_has_handler(std::string_view name) noexcept {
	return find_handler(name) != nullptr;
}

// --- the extension table (#165) ---------------------------------------------
//
// Defined HERE rather than in shell_state.cpp for the reason `classify_builtin`
// is: `kBuiltinRegistry` lives in this translation unit's header, and the
// collision check is the whole content of the setter.

bool shell_state::set_extension_builtins(std::span<const extension_builtin> table) {
	// CORE WINS, AT INSTALL TIME AND WHOLE. A table naming a core builtin is
	// refused entirely rather than filtered: a partially installed set is a shell
	// whose behaviour depends on which row was wrong, and the honest answer to a
	// build that shipped `cd` twice is to run without the extension set and say
	// so. Every name is checked so one report names every collision.
	bool collided = false;
	for (const extension_builtin& one : table) {
		if (find_core(one.name) == nullptr)
			continue;
		report("leshnici: %.*s is already a shell builtin",
		       static_cast<int>(one.name.size()), one.name.data());
		collided = true;
	}
	if (collided)
		return false;
	_shipped_builtins = table;
	_pack_builtins = nullptr;
	_pack_builtin_count = 0;
	install_extension_builtins();
	return true;
}

bool shell_state::set_extension_builtins(std::span<const extension_builtin> table,
                                         std::span<const extension_builtin> for_packs) {
	if (!set_extension_builtins(table))
		return false;
	_pack_builtins = for_packs.data();
	_pack_builtin_count = static_cast<uint8_t>(for_packs.size());
	return true;
}

std::span<const extension_builtin> shell_state::pack_builtins() const noexcept {
	return {_pack_builtins, _pack_builtins_on ? _pack_builtin_count : std::size_t{0}};
}

// THE PACKS' ROWS come and go (#519), and no shell without a pack compares a word
// with them. Where they stand right behind the shipped ones the table only grows.
void shell_state::show_pack_builtins(bool on) {
	if (on == _pack_builtins_on)
		return;
	_pack_builtins_on = on;
	install_extension_builtins();
}

void shell_state::install_extension_builtins() {
	const std::span<const extension_builtin> packs = pack_builtins();
	if (_registered_builtins.empty() &&
	    (packs.empty() || packs.data() == _shipped_builtins.data() + _shipped_builtins.size())) {
		_extension_builtins = _shipped_builtins.data();
		_extension_builtin_count = _shipped_builtins.size() + packs.size();
	} else {
		merge_extension_builtins();
	}
}

// THE MERGE (#260). Registered rows first, so the lookup's first match is the
// user's; then every shipped row no registered one shadows. Config time only:
// rebuilt on a registration, never on a lookup.
void shell_state::merge_extension_builtins() {
	_merged_builtins.clear();
	_merged_builtins.reserve(_registered_builtins.size() + _shipped_builtins.size() +
	                         pack_builtins().size());
	for (const extension_builtin& one : _registered_builtins)
		_merged_builtins.push_back(one);
	for (const std::span<const extension_builtin> rows : {_shipped_builtins, pack_builtins()})
		for (const extension_builtin& one : rows)
			if (registered_builtin(one.name) == nullptr)
				_merged_builtins.push_back(one);
	_extension_builtins = _merged_builtins.data();
	_extension_builtin_count = _merged_builtins.size();
}

std::int32_t shell_state::add_extension_builtin(std::string_view name, lesh_builtin_fn fn,
                                                void* userdata) {
	if (note_unscoped(unscoped::extension))
		return LESH_ERR_REFUSED;
	if (find_core(*this, name) != nullptr)
		return LESH_ERR_REFUSED;
	for (extension_builtin& mine : _registered_builtins)
		if (mine.name == name) {
			mine.abi_fn = fn;
			mine.userdata = userdata;
			mine.abi_help = nullptr;
			mine.help_userdata = nullptr;
			merge_extension_builtins();
			return LESH_OK;
		}
	// The name's bytes never move and stay until the shell goes, a removal's
	// included: registration is config time, a handful per session.
	extension_builtin row{};
	row.name = _registered_names.keep(name);
	row.abi_fn = fn;
	row.userdata = userdata;
	_registered_builtins.push_back(row);
	merge_extension_builtins();
	return LESH_OK;
}

bool shell_state::remove_extension_builtin(std::string_view name) {
	if (note_unscoped(unscoped::extension))
		return false;
	for (std::size_t i = 0; i < _registered_builtins.size(); ++i) {
		if (_registered_builtins[i].name != name)
			continue;
		_registered_builtins.erase(_registered_builtins.begin() + static_cast<std::ptrdiff_t>(i));
		merge_extension_builtins();
		return true;
	}
	return false;
}

bool shell_state::set_extension_help(std::string_view name, lesh_builtin_help_fn fn, void* userdata) {
	for (extension_builtin& mine : _registered_builtins)
		if (mine.name == name) {
			mine.abi_help = fn;
			mine.help_userdata = fn == nullptr ? nullptr : userdata;
			merge_extension_builtins();
			return true;
		}
	return false;
}

const extension_builtin* shell_state::registered_builtin(std::string_view name) const noexcept {
	for (const extension_builtin& mine : _registered_builtins)
		if (mine.name == name)
			return &mine;
	return nullptr;
}

std::span<const extension_builtin> shell_state::extension_builtins() const noexcept {
	return {_extension_builtins, _extension_builtin_count};
}

namespace {

// The one lookup, so the three questions below and the dispatch cannot disagree
// about what is visible. Null when the option is off, when nothing is installed,
// or when no row matches.
[[nodiscard]] const extension_builtin* find_extension(const shell_state& state,
                                                      std::string_view name) noexcept {
	const bool enabled = state.extension_builtins_enabled();
	// With `leshnici` off a pack's aliases still call these (#519).
	for (const extension_builtin& one : enabled ? state.extension_builtins() : state.pack_builtins())
		if (one.name == name)
			return &one;
	return nullptr;
}

} // namespace

uint8_t first_gated_builtin() noexcept {
	return static_cast<uint8_t>(kFirstOfSome - kBuiltinTable.data());
}

builtin_lookup find_builtin(const shell_state& state, std::string_view name) noexcept {
	builtin_lookup found;
	// The core first, for the reason classify_builtin's overload below gives.
	if (const builtin_descriptor* core = find_core(state, name); core != nullptr) {
		const auto row = static_cast<std::size_t>(core - kBuiltinTable.data());
		found.kind = core->kind;
		found.output = core->output;
		found.in_executor = kExecutorRow[row];
		found.handler = kHandlerRow[row];
		return found;
	}
	if (find_extension(state, name) != nullptr) {
		found.kind = builtin_kind::regular;
		found.extension = true;
	}
	return found;
}

bool extension_is_reader(const shell_state& state, std::string_view name) noexcept {
	if (find_core(state, name) != nullptr)
		return false;
	const extension_builtin* const one = find_extension(state, name);
	return one != nullptr && one->reader && one->abi_fn == nullptr;
}

bool extension_is_own_function(const shell_state& state, std::string_view name) noexcept {
	const extension_builtin* const one = find_extension(state, name);
	return one != nullptr && one->own_function;
}

bool extension_declines(const shell_state& state, char** argv,
                        std::span<const std::string_view> assignments, bool standard_path) {
	const extension_builtin* const one = find_extension(state, argv[0]);
	return one != nullptr && one->declines != nullptr &&
	       (standard_path || one->declines(state, argv, assignments));
}

waits_for extension_waits(const shell_state& state, char** argv) {
	const extension_builtin* const one = find_extension(state, argv[0]);
	return one != nullptr && one->waits != nullptr ? one->waits(argv) : waits_for::nothing;
}

builtin_kind classify_builtin(const shell_state& state, std::string_view name) noexcept {
	// The CORE first, always: `set_extension_builtins` has already refused any
	// name that could reach this line twice, so the order is a statement rather
	// than a tie-break - and it stays correct if the guard is ever weakened.
	if (const builtin_descriptor* core = find_core(state, name); core != nullptr)
		return core->kind;
	// Regular, never special. POSIX 2.14's set is closed and a failing `ls` must
	// not end a script that turned the option on.
	return find_extension(state, name) != nullptr ? builtin_kind::regular
	                                              : builtin_kind::none;
}

bool builtin_has_handler(const shell_state& state, std::string_view name) noexcept {
	return (find_handler(name) != nullptr && find_core(state, name) != nullptr) ||
	       find_extension(state, name) != nullptr;
}

builtin_home builtin_home_of(std::string_view name) noexcept {
	const builtin_descriptor* core = find_core(name);
	return core != nullptr ? core->home : builtin_home::table;
}

builtin_report builtin_report_of(std::string_view name) noexcept {
	const builtin_descriptor* core = find_core(name);
	return core != nullptr ? core->report : builtin_report::name;
}

builtin_output builtin_output_of(std::string_view name) noexcept {
	const builtin_descriptor* core = find_core(name);
	return core != nullptr ? core->output : builtin_output::writes;
}

namespace {

// What one leshnici invocation noted - see note_broken_pipe. Plain statics: a
// builtin runs on the shell's one thread, and the seam below resets them per
// invocation, so the only reader is the invocation that wrote them.
bool g_noted = false;
const char* g_noted_words = nullptr;

// What stdio still holds for a pipe nobody reads, thrown away with the error, or
// the executor's flush after the builtin would write it again and
// `drop_unwritable_output` add an `I/O error` no external utility prints.
void discard_unwritten_output() noexcept {
#if LESH_HAS_STDIO_EXT
	__fpurge(stdout);
#else
	(void)::fpurge(stdout);
#endif
	std::clearerr(stdout);
}

// THE ONE GUARD (#233): every leshnici builtin ends on a dead pipe the way the
// external it replaces ends, seen from the shell. An external dies of the
// signal - 141, nothing said, and an enclosing `( )` carries on, as it does in
// bash, zsh, dash and fish. An external that INHERITED an ignore - a user's
// `trap '' PIPE`, or one the shell was started with - sees EPIPE instead and
// exits `write_failure` with GNU's message; `ignore_reaches_command` is the same
// predicate `become_command` hands the external its disposition by, so the two
// cannot drift. A `trap 'cmd' PIPE` does not run: the exec'd utility has the
// handler reset to the default and dies, so the shell never receives it.
//
// NOTHING PER WRITE AND NO SYSCALL PER CALL. The window is two stores to a
// `sig_atomic_t`, inside which the shell's SIGPIPE handler only records (see
// g_pipe_owned); a write that fails returns EPIPE and the utility notes it on
// its failure path. The flush is the executor's own, moved inside the window so
// a small output - all of it still in stdio when the utility returns - breaks
// here and not after. Three ways to learn of it, all off the hot path:
//
//   - the utility noted EPIPE (its own write failed, or `tail -f` polled);
//   - this flush failed with EPIPE (stdio kept the bytes);
//   - stdout is in error and the handler fired (a write the utility does not
//     check, which is `ls`'s whole output path, as it is GNU ls's).
//
// A SIGPIPE THE UTILITY DID NOT CAUSE - `kill -PIPE` landing inside the window -
// is not this guard's to answer: it is the default action, delivered late, and
// the shell dies of it here. Pending before the window began, under a user's
// trap, it is left for the trap.
//
// `one` IS NOT READ AFTER THE CALL (#313). It is a row of the merged table, and
// a registered builtin may unregister itself or register another while it runs
// - a `lesh.lazy` placeholder does exactly that once its module loads - which
// rebuilds the table and frees the row and its name. What the failure path
// needs is copied first; the name it reports is `argv[0]`, the word the row was
// found by, which the caller owns for the whole call.
// FD 1, CAUGHT FOR A CAPTURE (#433 item 3). Inside a `$( )` the shell runs in
// itself, a C builtin's fd 1 is the shell's - a terminal, say - and not where
// the substitution's output goes. Around the call fd 1 is an UNLINKED
// TEMPORARY FILE: not a pipe, which a builtin writing more than 64 KiB would
// fill with nobody reading it, the reader being this thread. What the builtin
// asks the kernel then agrees with the context - not a terminal, as in a fork -
// and what it writes there, by write(2), printf or a child it runs, is
// appended to the capture when it returns: after whatever it wrote through
// `ctx->write`, which went to the capture at once. The saved fd 1 sits at 10
// or above, close-on-exec.
//
// The limits, documented in abi.h: a builtin that keeps fd 1, or writes from
// a thread of its own after returning, writes where fd 1 was.
//
// THE FILE IS KEPT for the next call, emptied: making one is a create and an
// unlink in $TMPDIR, most of what the call would cost (a Lua command in a
// `$( )`: 136 us made fresh each time, against 35 at the top level). It is
// taken again only by the process that made it - a forked child would share
// its offset and its bytes - when no call is using it, and only while the
// descriptor is still that file, which a script's `exec 12>x` could replace.
struct kept_fd1 {
	int fd = -1;
	pid_t owner = 0;
	dev_t dev = 0;
	ino_t ino = 0;
	bool busy = false;
};
kept_fd1 g_kept_fd1;

class fd1_capture {
public:
	// False, having reported, when no file could be made; fd 1 is untouched.
	bool begin(shell_state& state) {
		_file = take_kept();
		if (_file < 0)
			_file = make_file(state);
		if (_file < 0)
			return false;
		_saved = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 10);
		// The shell's own stdio first: nothing it holds is the builtin's.
		std::fflush(stdout);
		if (_saved < 0 || ::dup2(_file, STDOUT_FILENO) < 0) {
			report("fd 1: %s", std::strerror(errno));
			end(nullptr);
			return false;
		}
		return true;
	}

private:
	int take_kept() noexcept {
		kept_fd1& k = g_kept_fd1;
		if (k.fd < 0 || k.busy)
			return -1;
		struct stat st{};
		if (k.owner != ::getpid() || ::fstat(k.fd, &st) != 0 || st.st_dev != k.dev || st.st_ino != k.ino ||
		    st.st_nlink != 0) {
			k.fd = -1;  // not ours to close any more
			return -1;
		}
		k.busy = true;
		_kept = true;
		return k.fd;
	}

	int make_file(shell_state& state) {
		std::string_view dir;
		if (!state.lookup("TMPDIR", dir) || dir.empty())
			dir = "/tmp";
		constexpr std::string_view kName = "/lesh-out.XXXXXX";
		tl::string path;
		path.reserve(dir.size() + kName.size() + 1);
		path.append(dir);
		path.append(kName);
		const int made = ::mkstemp(path.data());
		if (made < 0) {
			report("%s: %s", path.c_str(), std::strerror(errno));
			return false;
		}
		(void)::unlink(path.c_str());
		const int file = ::fcntl(made, F_DUPFD_CLOEXEC, 10);
		::close(made);
		if (file < 0) {
			report("fd 1: %s", std::strerror(errno));
			return -1;
		}
		kept_fd1& k = g_kept_fd1;
		struct stat st{};
		if (k.fd < 0 && ::fstat(file, &st) == 0) {
			k = {file, ::getpid(), st.st_dev, st.st_ino, true};
			_kept = true;
		}
		return file;
	}

public:
	// Puts fd 1 back and appends what landed in the file to `sink`.
	void end(tl::string* sink) noexcept {
		if (_saved >= 0) {
			// What the builtin left in stdio is its own, and is fd 1's.
			std::fflush(stdout);
			(void)::dup2(_saved, STDOUT_FILENO);
			::close(_saved);
			_saved = -1;
		}
		if (_file < 0)
			return;
		if (sink != nullptr) {
			char buffer[16384];
			off_t at = 0;
			for (;;) {
				const ssize_t got = ::pread(_file, buffer, sizeof buffer, at);
				if (got < 0 && errno == EINTR)
					continue;
				if (got <= 0)
					break;
				sink->append(std::string_view{buffer, static_cast<size_t>(got)});
				at += got;
			}
		}
		// Emptied and rewound: a write at the old offset would leave a hole of NULs.
		if (_kept && ::ftruncate(_file, 0) == 0 && ::lseek(_file, 0, SEEK_SET) == 0) {
			g_kept_fd1.busy = false;
		} else {
			if (_kept)
				g_kept_fd1.fd = -1;
			::close(_file);
		}
		_file = -1;
		_kept = false;
	}

private:
	int _file = -1;
	int _saved = -1;
	bool _kept = false;
};

// How many extension builtins are running, outermost first: a nested one (a
// Lua command's `lesh.cmd('ls')`) keeps the outer's context to give back.
uint32_t g_extension_depth = 0;

[[nodiscard]] builtin_result run_extension(shell_state& state, const extension_builtin& one,
                                           char** argv) {
	// IN THE LAYER, NOT A FORK (#433). Lua's state and a C module's are their
	// own and live as long as the shell (#331 decision 2): a `$( )` run in
	// this process runs the builtin there, its output going through the
	// context's writer into the capture, and what it does to the SHELL goes
	// through shell_state, which the layer puts back. The call cannot be
	// forked out of - its frames are on this stack - so nothing it runs may
	// fork lazily from a layer open at its start (raise_lazy_floor).
	const int write_failure = one.write_failure;
	work_begins();
	// A nested call refreshes the struct its caller is holding: the caller's
	// facts are kept, and given back when it returns. Only a nested call pays.
	const bool nested = g_extension_depth != 0;
	builtin_context outer_context;
	const uint64_t refreshes = state.builtin_context_refreshes();
	if (nested) [[unlikely]]
		outer_context = state.builtin_context_for_call();
	const builtin_context& ctx = state.builtin_context_for_call();
	const uint32_t floor = state.raise_lazy_floor();
	++g_extension_depth;
	const bool trap_pending = g_pending[SIGPIPE] != 0;
	// AN EXTENSION BUILTIN MAY RUN ANOTHER (#318): a `lesh.lazy` placeholder runs
	// the function its module defined, and that function's `cat` is a builtin too.
	// The inner call reports its own failure; what it noted and the window it
	// closed are put back when it returns, so the outer call answers only for
	// writes of its own and `hello: write error` never follows `cat`'s line.
	const bool outer_noted = g_noted;
	const char* const outer_words = g_noted_words;
	const sig_atomic_t outer_owned = g_pipe_owned;
	g_noted = false;
	g_noted_words = nullptr;
	g_pipe_caught = 0;
	g_pipe_owned = 1;

	builtin_result out;
	int ended = 0;
	if (one.abi_fn != nullptr) {
		// A C builtin may write fd 1 directly: inside a capture fd 1 is a file
		// whose bytes join the capture after the call.
		tl::string* const sink = ctx.capture;
		fd1_capture caught;
		const bool catching = sink != nullptr && caught.begin(state);
		if (sink != nullptr && !catching) {
			out = {1};
		} else {
			out = {one.abi_fn(&ctx, argv, one.userdata)};
			if (catching)
				caught.end(sink);
		}
	} else {
		utility_window window;
		out = one.fn(state, ctx, argv);
		if (!g_noted && !utility_ended() && std::fflush(stdout) != 0 && errno == EPIPE)
			note_broken_pipe("write error");
		ended = window.close();
		if (ended == utility_window::kInJob) [[unlikely]] {
			// This process is the job (#484). Its SIGPIPE is at the default, so a
			// reader gone is noted only where that is ignored.
			if (g_noted) {
				out.status = write_failure;
				if (g_noted_words != nullptr)
					report("%s: %s: %s", argv[0], g_noted_words, std::strerror(EPIPE));
				discard_unwritten_output();
			}
			window.leave(out.status);
		}
	}
	if (ended == SIGTSTP) [[unlikely]] {
		// All it had written went out before the fork; the rest is the job's.
		g_noted = false;
		discard_unwritten_output();
		out = {128 + ended, control_flow::went_to_a_job};
	} else if (ended != 0 && !g_noted) [[unlikely]] {
		// A signal ended it (#470). What it had written and stdio still holds goes
		// out if somebody can take it, as an external's would have gone.
		pollfd room{.fd = STDOUT_FILENO, .events = POLLOUT, .revents = 0};
		if (std::ferror(stdout) != 0 || ::poll(&room, 1, 0) != 1 || (room.revents & POLLOUT) == 0 ||
		    std::fflush(stdout) != 0)
			discard_unwritten_output();
		out = {128 + ended};
	}
	--g_extension_depth;
	state.set_private_input(false);  // a builtin that did not ask
	state.restore_lazy_floor(floor);
	if (nested && state.builtin_context_refreshes() != refreshes) [[unlikely]]
		state.restore_builtin_context(outer_context);

	bool broke = g_noted;
	const char* words = g_noted_words;
	if (!broke && std::fflush(stdout) != 0 && errno == EPIPE) {
		broke = true;
		words = "write error";
	}
	if (!broke && g_pipe_caught != 0 && std::ferror(stdout) != 0) {
		broke = true;
		words = "write error";
	}
	g_noted = outer_noted;
	g_noted_words = outer_words;
	g_pipe_owned = outer_owned;
	if (!broke) {
		if (g_pipe_caught != 0)
			die_of_sigpipe();
		return out;
	}
	g_pipe_caught = 0;
	if (!trap_pending)
		g_pending[SIGPIPE] = 0;  // a user handler's flag, set by this write
	discard_unwritten_output();
	if (state.signals().ignore_reaches_command(SIGPIPE)) {
		out.status = write_failure;
		if (words != nullptr)
			report("%s: %s: %s", argv[0], words, std::strerror(EPIPE));
	} else {
		out.status = 128 + SIGPIPE;
	}
	out.flow = control_flow::normal;
	return out;
}

} // namespace

void note_broken_pipe(const char* words) noexcept {
	if (g_noted)
		return;  // the first failure is the one the external would have died on
	g_noted = true;
	g_noted_words = words;
}

bool broken_pipe_noted() noexcept {
	return g_noted;
}

bool nested_in_extension() noexcept {
	return g_extension_depth > 1;
}

void reader_went_to_a_job() noexcept {
	went_to_a_job();
	note_broken_pipe(nullptr);
}

bool zsh_refuses_count(const shell_state& state, std::string_view who, char* const* operands,
                       size_t low, size_t high) {
	size_t count = 0;
	while (operands[count] != nullptr && count <= high)
		++count;
	if ((count >= low && count <= high) || !state.like_zsh())
		return false;
	report_zsh(who, count < low ? "not enough arguments" : "too many arguments");
	return true;
}

builtin_result refuse_name(const shell_state& state, std::string_view who, std::string_view name) {
	const int width = static_cast<int>(name.size());
	if (state.current_emulation().shell == emulation::bash) {
		if (who == "unset")
			return {0};  // no variable and no function: nothing to do
		report("%.*s: `%.*s': not a valid identifier", static_cast<int>(who.size()), who.data(),
		       width, name.data());
		return {1};
	}
	if (!state.like_zsh()) {
		report("%.*s: %.*s: bad variable name", static_cast<int>(who.size()), who.data(), width,
		       name.data());
		return {2};
	}
	if (who == "unset")
		report_zsh(who, "%.*s: invalid parameter name", width, name.data());
	else
		report_zsh(who == "read" ? std::string_view{} : who,
		           !name.empty() && name[0] >= '0' && name[0] <= '9'
		               ? "not an identifier: %.*s"
		               : "not valid in this context: %.*s",
		           width, name.data());
	return {1, control_flow::exit_shell, 1, failure_kind::aborts};
}

bool try_run_builtin(shell_state& state, char** argv, builtin_result& out,
                     bool demoted) {
	if (argv == nullptr || argv[0] == nullptr)
		return false;
	return run_builtin(state, find_builtin(state, argv[0]), argv, out, demoted);
}

bool run_builtin(shell_state& state, const builtin_lookup& found, char** argv,
                 builtin_result& out, bool demoted) {
	if (found.handler != builtin_lookup::kNoHandler) {
		out = kBuiltins[found.handler].fn(state, argv);

		// UNDER errorabort A REFUSED READONLY WRITE IS AN ERROR ABORT (#285, #329,
		// owner 2026-12-19), whichever builtin refused it: `export`, `readonly`,
		// `typeset`, `unset`, `read`, `printf -v`. Every refusal reports through
		// report_readonly, so asking it here is one rule for all of them. Taken
		// on every failure, so a refusal POSIX mode reported is not left over.
		// In bash the builtin fails and the line goes on, except after arithmetic
		// that cannot be read for an integer: that takes the line, as `i=1+` does.
		if (out.status != 0 && shell_state::take_integer_report()) [[unlikely]] {
			out = {1, control_flow::exit_shell, 1, failure_kind::discards};
			return true;
		}
		if (out.status != 0 && shell_state::take_readonly_report() &&
		    state.opts().on(zsh_opt::opt::errorabort)) {
			if (state.current_emulation().shell != emulation::bash) {
				out.flow = control_flow::exit_shell;
				out.failure = failure_kind::aborts;
				return true;
			}
			out.status = 1;
			if ((state.opts().shopts & shopt::kPosix) == 0)
				return true;
		}

		// POSIX 2.8.1: a failing SPECIAL builtin exits a non-interactive shell. The
		// same failure in a regular builtin does not. This is the one place that
		// distinction is applied, so it cannot be forgotten per-builtin.
		//
		// THREE CONDITIONS, NOT ONE, and the two that were missing are #66. The rule
		// asks which builtin (special), who is asking (`command` demotes it, as it
		// already demoted the assignment and the redirection failure) and WHICH ERROR
		// (2.8.1 lists the classes, and an operation that simply failed is on none of
		// them - see failure_kind). Reading only the status made every one of a
		// special builtin's failures a syntax error, which is how an unknown signal
		// name came to end a script at a line that had handled it.
		if (out.flow == control_flow::normal && out.status != 0 && !demoted &&
		    out.failure == failure_kind::usage &&
		    found.kind == builtin_kind::special && !state.interactive() &&
		    state.opts().on(zsh_opt::opt::posixbuiltins))
			out.flow = control_flow::exit_shell;
		return true;
	}

	// AFTER the core tables and only when the option is on (#165). No special-
	// builtin rule is applied to what comes back: an extension builtin is regular
	// by construction (see classify_builtin's overload), so the block above has
	// nothing to say about it, and `failure_kind` never turns into an exit.
	//
	// `demoted` is not consulted for the same reason. `command ls` demotes
	// properties only a SPECIAL builtin has; a regular one has neither of them,
	// and the executor has already taken the function table out of the question
	// before it got here.
	//
	// Found AGAIN by name rather than carried from the lookup: the table may have
	// been rebuilt since, and its rows with it (#313).
	if (!found.extension)
		return false;
	if (const extension_builtin* one = find_extension(state, argv[0]); one != nullptr) {
		out = run_extension(state, *one, argv);
		return true;
	}
	return false;
}

void list_bash_builtins(const shell_state& state, builtin_choice which,
                        tl::vector<std::string_view>& into) {
	for (const auto& d : kBuiltinTable)
		if (bash_has(&d) &&
		    (which == builtin_choice::all ||
		     state.builtin_disabled(static_cast<size_t>(&d - kBuiltinTable.data())) ==
		         (which == builtin_choice::disabled)))
			into.push_back(d.name);
	std::sort(into.begin(), into.end());
}

} // namespace lesh::runtime
