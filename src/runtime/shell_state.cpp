#include "runtime/shell_state.h"
#include "runtime/alias_packs.h"
#include "runtime/bash_tables.h"
#include "runtime/builtins.h"

#include "runtime/diagnostic.h"
#include "runtime/name_filter.h"
#include "runtime/prompt_escapes.h"
#include "runtime/unique.h"
#include "sound/engine.h"
#include "syntax/deparse.h"
#include "syntax/parser.h"
#include "substrate/grapheme.h"
#include "substrate/high_fd.h"
#include "substrate/version.h"
#include "substrate/environ.h"
#include "substrate/lazy_symbol.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"
#include "substrate/unicode_ctype.h"
#include "leshtl/decimal.h"
#include "leshtl/hash.h"
#include "leshtl/nul_terminated.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <cstdlib>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LESH_ALIAS_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(LESH_ALIAS_ASAN)
#define LESH_ALIAS_ASAN 1
#endif
#ifndef LESH_ALIAS_ASAN
#define LESH_ALIAS_ASAN 0
#endif
#if LESH_ALIAS_ASAN
#include <sanitizer/asan_interface.h>
#endif
#include <tuple>
#include <climits>
#include <pwd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <sys/utsname.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <cerrno>
#include <sys/auxv.h>
#endif

namespace lesh::runtime {

// `enter_subshell`'s sixth fact (#316): in the child, the parent's private
// descriptors. The table is the parent's copy, so it is only cleared here.
void shell_state::close_parent_fds() noexcept {
	for (int& each : _parent_fds)
		if (each >= 0) {
			(void)::close(each);
			each = -1;
		}
	_parent_fd_count = 0;
}

namespace {

// fchdir restores a layer's directory from the held fd. On macOS it is resolved
// on first use, not imported: nothing at exec needs it (dynamic_surface.py).
// An unresolved symbol is a failed fchdir.
bool lazy_fchdir(int fd) noexcept {
#if defined(__APPLE__)
	using fn_t = int (*)(int);
	static const fn_t fn = reinterpret_cast<fn_t>(lesh_lazy_symbol("fchdir"));
	return fn != nullptr && fn(fd) == 0;
#else
	return ::fchdir(fd) == 0;
#endif
}

constexpr std::string_view kZshPs4 = "+%N:%i> ";

// This process's own executable path. There is no portable call for it: macOS has
// _NSGetExecutablePath, Linux has /proc/self/exe. The alternative - trusting
// argv[0] - is wrong the moment the shell is found on PATH.
//
// macOS answers the path exec was given, a symlink's own name kept, so a lesh
// started as `sh` re-execs a script without a shebang as `sh`, in the sh preset.
// /proc/self/exe is the resolved file, and on Linux the same script ran in the
// lesh preset (#380). Linux keeps the given path too: AT_EXECFN, which for a
// shebang start names the script, where argv[0] is the interpreter as the
// shebang wrote it. Each is taken only when it is this image, made absolute
// against the directory the shell started in; /proc/self/exe otherwise.
tl::string resolve_own_path() {
	// PATH_MAX on the stack: a longer path is one no exec could have named.
	char buffer[PATH_MAX];
#if defined(__APPLE__)
	uint32_t size = sizeof buffer;
	if (_NSGetExecutablePath(buffer, &size) != 0)
		return {};
	return tl::string{std::string_view{buffer}};
#else
	struct stat self{};
	if (::stat("/proc/self/exe", &self) == 0) {
		const char* given[] = {reinterpret_cast<const char*>(::getauxval(AT_EXECFN)),
		                       program_invocation_name};
		for (const char* path : given) {
			struct stat st{};
			if (path == nullptr || std::strchr(path, '/') == nullptr || ::stat(path, &st) != 0 ||
			    st.st_dev != self.st_dev || st.st_ino != self.st_ino)
				continue;
			tl::string own;
			if (path[0] != '/') {
				if (::getcwd(buffer, sizeof buffer) == nullptr)
					continue;
				own.assign(std::string_view{buffer});
				own.push_back('/');
			}
			own.append(std::string_view{path});
			return own;
		}
	}
	const ssize_t got = readlink("/proc/self/exe", buffer, sizeof buffer - 1);
	if (got <= 0)
		return {};
	return tl::string{std::string_view{buffer, static_cast<size_t>(got)}};
#endif
}

// Why the last refused `set` refused, for `report_readonly` to word (#186). Null
// is "readonly", the only reason there was before the editor's variables.
// Thread-local because diagnostics are per thread; static storage because the
// reporter is static.
thread_local const char* t_refusal = nullptr;
// element_target's refusal of a scalar, compared by address.
constexpr const char* kScalarRefusal = "subscript assignment to a scalar is not supported";
// array_target's refusal of an Array whose elements have attributes (#469),
// compared by address: write_derived makes the write again.
constexpr const char* kDeriveFirst = "attributes";
// An odd list for a hash, which zsh words without the name.
constexpr const char* kOddPairs = "bad set of key/value pairs for associative array";
constexpr const char* kNotAName = "not an identifier";
// A refusal that names the value (#262), worded into storage that outlives the
// call so `report_readonly` can print it.
thread_local tl::string t_refusal_text;
// Whether the last report_readonly was for a readonly variable, for the
// executor's assignment error to ask (take_readonly_report).
thread_local bool t_readonly_reported = false;
// The same for a number bash cannot read, and what the refusal leaves for it.
thread_local bool t_integer_reported = false;
thread_local bool t_integer_refused = false;

// A count: decimal digits and nothing else. False for empty, a sign, or more
// than fits.
bool parse_count(std::string_view text, std::uint64_t& out) noexcept {
	if (text.empty())
		return false;
	std::uint64_t value = 0;
	const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
	if (ec != std::errc{} || end != text.data() + text.size())
		return false;
	out = value;
	return true;
}

} // namespace

namespace write_hooks {

bool is_count_variable(std::string_view name) noexcept {
	return name == "SAVEHIST" || name == "HISTSIZE";
}

bool is_history_setting(std::string_view name) noexcept {
	return name == "SAVEHIST" || name == "LESH_HISTDIR";
}

bool is_editor_setting(std::string_view name) noexcept {
	return name == "WORDCHARS";
}

bool is_terminal_setting(std::string_view name) noexcept {
	return name == "TERM" || name == "COLORTERM" || name == "NO_COLOR";
}

bool is_context_setting(std::string_view name) noexcept {
	switch (name.size()) {
		case 3: return name == "PWD";
		case 4: return name == "HOME" || name == "LANG";
		case 5: return name == "SHLVL";
		case 6: return name == "LC_ALL";
		case 8: return name == "CLICOLOR" || name == "LC_CTYPE";
		case 14: return name == "CLICOLOR_FORCE";
		default: return false;
	}
}

bool is_ui_setting(std::string_view name) noexcept {
	constexpr std::string_view color = "LESH_COLOR_";
	if (name.size() > color.size() && name.substr(0, color.size()) == color)
		return true;
	return name == "LESH_UI_CHROME" || name == "LESH_POPUP_CHROME" || name == "LESH_HISTORY_CHROME"
	       || name == "LESH_DIRS_CHROME";
}

namespace {
struct special_pair {
	std::string_view scalar;
	std::string_view array;
};
constexpr std::array<special_pair, 6> kSpecialTies = {{
	{"PATH", "path"},       {"FPATH", "fpath"},             {"CDPATH", "cdpath"},
	{"MANPATH", "manpath"}, {"MODULE_PATH", "module_path"}, {"MAILPATH", "mailpath"},
}};
} // namespace

bool special_tie(std::string_view name, std::string_view& scalar,
                 std::string_view& array) noexcept {
	for (const special_pair& p : kSpecialTies) {
		if (p.scalar == name || p.array == name) {
			scalar = p.scalar;
			array = p.array;
			return true;
		}
	}
	return false;
}

bool prompt_partner(std::string_view name, std::string_view& partner) noexcept {
	static constexpr std::array<std::pair<std::string_view, std::string_view>, 7> kPairs = {{
		{"PS1", "PROMPT"}, {"PS2", "PROMPT2"}, {"PS3", "PROMPT3"},
		{"PS4", "PROMPT4"}, {"RPS1", "RPROMPT"}, {"RPS2", "RPROMPT2"},
		{"histchars", "HISTCHARS"},
	}};
	for (const auto& [posix, zsh] : kPairs) {
		if (name == posix) {
			partner = zsh;
			return true;
		}
		if (name == zsh) {
			partner = posix;
			return true;
		}
	}
	return false;
}

// Whether `name` is one a write must do more than store (#327): the line
// editor's four (editor_console::variable_named), OPTIND, PATH, FUNCNEST, the
// history settings (is_count_variable, is_history_setting), the editor's
// WORDCHARS (is_editor_setting, #374), the colour variables
// (is_terminal_setting, #377), both sides of
// zsh's special ties (special_tie, #367) and both names of a prompt or of
// $histchars (prompt_partner). The exact set
// rather than a looser precheck, and every name added to any of those lists
// must be added here, or its hook stops running on assignment.
//
// A PRECHECK ON THE NAME rather than a bit on the table entry: the editor's
// names and a first assignment have no entry to carry one, and an entry is
// rebuilt wholesale by `local`, by scope exit and by the environment import,
// each of which would have to remember to set it. A switch on the length
// cannot fall out of step with any of them - and WriteHooks* pins it to them.
//
// ALWAYS INLINED: with the tie's eleven names the switch grew past what the
// inliner takes on its own, and a call on every write of every name cost the
// #322 loop 0.3% (#367).
[[gnu::always_inline]] bool has_write_hook(std::string_view name) noexcept {
	switch (name.size()) {
		case 3:
			return name[0] == 'P' &&
			       ((name[1] == 'S' && name[2] >= '1' && name[2] <= '4') ||
			        (name[1] == 'W' && name[2] == 'D'));
		case 4:
			return name == "PATH" || name == "path" || name == "TERM" || name == "RPS1" ||
			       name == "RPS2" || name == "HOME" || name == "LANG" || name == "argv";
		case 5:  return name == "FPATH" || name == "fpath" || name == "SHLVL";
		case 6:
			return name == "OPTIND" || name == "BUFFER" || name == "CURSOR" ||
			       name == "CDPATH" || name == "cdpath" || name == "PROMPT" || name == "LC_ALL" || name == "RANDOM" ||
			       name == "GROUPS";
		case 7:
			return name == "LBUFFER" || name == "RBUFFER" || name == "MANPATH" ||
			       name == "manpath" || name == "PROMPT2" || name == "PROMPT3" ||
			       name == "PROMPT4" || name == "RPROMPT" || name == "SECONDS" ||
			       name == "BASHPID" || name == "SRANDOM" || name == "signals";
		case 8:
			return name == "FUNCNEST" || name == "SAVEHIST" || name == "HISTSIZE" ||
			       name == "MAILPATH" || name == "mailpath" || name == "NO_COLOR" ||
			       name == "RPROMPT2" || name == "CLICOLOR" || name == "LC_CTYPE" ||
			       name == "BASHOPTS" || name == "FUNCNAME" || name == "DIRSTACK" ||
			       name == "dirstack";
		case 9:
			return name == "WORDCHARS" || name == "COLORTERM" || name == "SHELLOPTS" ||
			       name == "histchars" || name == "HISTCHARS" || name == "BASH_ARGC" || name == "BASH_ARGV";
		case 10: return name == "pipestatus" || name == "PIPESTATUS" || name == "GLOBIGNORE" ||
			       name == "BASH_ARGV0";
		case 11:
			return name == "MODULE_PATH" || name == "module_path" || name == "BASH_SOURCE" ||
			       name == "BASH_LINENO";
		case 13: return name == "BASH_SUBSHELL" || name == "BASH_VERSINFO" || name == "BASH_XTRACEFD" ||
			        (name[0] == 'L' && is_ui_setting(name));
		case 12: return name == "LESH_HISTDIR" || name == "HISTFILESIZE" || is_ui_setting(name);
		case 14: return name == "CLICOLOR_FORCE" || (name[0] == 'L' && is_ui_setting(name));
		// Past twelve bytes only the UI's settings are hooked: one byte read
		// first, so a long name that is not one pays nothing more.
		default: return name.size() > 12 && name[0] == 'L' && is_ui_setting(name);
	}
}

} // namespace write_hooks

namespace {

using write_hooks::has_write_hook;
using write_hooks::is_count_variable;
using write_hooks::is_editor_setting;
using write_hooks::is_history_setting;
using write_hooks::is_terminal_setting;
using write_hooks::is_ui_setting;
using write_hooks::is_context_setting;

// $SECONDS' clock. The counter itself on arm64, because every shell reads it once
// at startup and clock_gettime there is a symbol to resolve first.
int64_t monotonic_nanoseconds() noexcept {
#if defined(__aarch64__)
	uint64_t ticks = 0;
	uint64_t frequency = 1;
	asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
	asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
	return static_cast<int64_t>(ticks / frequency * 1'000'000'000 +
	                            ticks % frequency * 1'000'000'000 / frequency);
#else
	timespec now{};
	::clock_gettime(CLOCK_MONOTONIC, &now);
	return static_cast<int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
#endif
}

int64_t nanoseconds(clockid_t clock) noexcept {
	timespec now{};
	::clock_gettime(clock, &now);
	return static_cast<int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

} // namespace

shell_state::shell_state() {
	zsh_opt::shell_flags = &_options.flags;
	shell_name::ascii_only = {&_options.flags, zsh_opt::flag(zsh_opt::opt::posixidentifiers)};
	_pid = static_cast<int>(getpid());
	_computed.started = monotonic_nanoseconds();
	_own_path = resolve_own_path();
	_own_identity = identity_of(_own_path);
	if (const char* lane = std::getenv("LESH_SPAWN"); lane != nullptr && std::string_view{lane} == "fork")
		_spawns_without_fork = false;
	if (const char* lane = std::getenv("LESH_SCRIPT"); lane != nullptr && std::string_view{lane} == "exec")
		_scripts_in_place = false;
	if (const char* lane = std::getenv("LESH_LAST"); lane != nullptr && std::string_view{lane} == "wait")
		_last_in_place = false;
	if (const char* lane = std::getenv("LESH_SUBSHELL"); lane != nullptr && std::string_view{lane} == "fork")
		_subshells_in_layer = false;
	// Seed from the process environment. Copying rather than borrowing is the
	// ADR-0007 decision: these strings are owned here and released in the
	// destructor, so the leak gate expects zero rather than "zero except envp".
	//
	// The index is sized once, for the environment and the dozen names seeded
	// below, so the import rehashes nothing (#350).
	size_t inherited_count = 0;
	char** const inherited_environ = process_environ();
	for (char** e = inherited_environ; e != nullptr && *e != nullptr; ++e)
		++inherited_count;
	_vars.reserve(inherited_count + 16);
	for (char** e = inherited_environ; e != nullptr && *e != nullptr; ++e) {
		const std::string_view entry{*e};
		const size_t eq = entry.find('=');
		if (eq == std::string_view::npos)
			continue;
		_vars.try_emplace(entry.substr(0, eq), entry.substr(eq + 1), true);
	}
	// An inherited FUNCNEST counts, as it does in zsh; the copy above bypasses the
	// hook in set().
	if (std::string_view inherited; lookup("FUNCNEST", inherited))
		note_function_nest(&inherited);
	// An inherited SAVEHIST that is a count counts; one that is not is left as
	// a string and ignored, since there is no assignment here to refuse.
	if (std::string_view inherited; lookup("SAVEHIST", inherited))
		note_history_setting("SAVEHIST", &inherited);
	// With no PATH in the environment the shell has one of its own, not
	// exported, as dash, bash and zsh do.
	if (_vars.find("PATH") == nullptr) [[unlikely]]
		_vars.insert_or_assign("PATH", variable{"/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin", false});
	// The lesh preset's ties (#367): an inherited PATH is `$path` too. main
	// takes them away again for the sh, ksh and bash presets.
	tie_specials();

	// PPID is a variable POSIX requires the shell to set at startup, not a special
	// parameter - it is assignable and it is NOT exported, which is what dash does
	// too. Set after the environment is copied so an inherited PPID cannot win.
	//
	// It was missing, and the yash signal tests use `kill -s SIG $PPID` from a child
	// shell for every case whose sender is another process: ninety of the 180 cases
	// per file could not send the signal at all.
	_vars.insert_or_assign("PPID", variable{tl::decimal{getppid()}, false});

	// zsh's four id parameters (#347): C02cond's %prep runs `chgrp $EGID`.
	// SEEDED, not answered per read: the ids change only through setuid(2),
	// which nothing in lesh calls, so a value written once is the value a
	// lookup would compute, and neither a read nor a miss pays anything. NOT
	// readonly, as in zsh, which lists them with the other parameters and never
	// as readonly; an assignment there tries a setuid, here it only replaces the
	// value. Not exported, in every preset - zsh's sh emulation keeps them too.
	for (const auto& [name, id] : {std::pair{"UID", ::getuid()}, std::pair{"EUID", ::geteuid()},
	                               std::pair{"GID", ::getgid()}, std::pair{"EGID", ::getegid()}})
		_vars.insert_or_assign(name, variable{tl::decimal{id}, false});

	// POSIX: OPTIND is initialised to 1 when the shell is invoked - which is why
	// this OVERRIDES an inherited value rather than importing it, and why it is
	// unexported: `OPTIND=7 sh -c 'echo $OPTIND'` prints 1 in dash too, and
	// getopts-p.tst asserts that a child shell sees its own 1 rather than the
	// parent's index. OPTARG is deliberately NOT initialised; POSIX says nothing
	// about it, and dash passes an inherited one through.
	_vars.insert_or_assign("OPTIND", variable{"1", false});

	// The rest of the set POSIX XCU 2.5.3 makes the SHELL's job to set, enumerated
	// once rather than discovered one conformance file at a time (#42). Every one
	// of these OVERRIDES an inherited value, because POSIX says the shell sets it
	// at invocation - `IFS=X dash -c 'printf "[%s]" "$IFS"'` prints the default,
	// which fsplit-p.tst asserts as 'default IFS (overriding environment
	// variable)'. None is exported, matching dash.
	//
	// IFS was the one that mattered: splitting read shell_state::ifs(), which falls
	// back to the default, so the MECHANISM was right while `echo "[$IFS]"` printed
	// nothing and `${IFS+set}` said unset. The variable and the mechanism disagreed.
	_vars.insert_or_assign("IFS", variable{kZshIfsDefault, false});
	// PS1, PS2 and PS4 have POSIX-specified defaults. PS4 is the one with a test:
	// option-p.tst's '$PS4' assigns it and expects `set -x` to use the assigned
	// value, and trace_command already reads the variable - it only lacked a
	// default to be overridden.
	_vars.insert_or_assign("PS1", variable{"$ ", false});
	_vars.insert_or_assign("PS2", variable{"> ", false});
	// zsh's PS4 names the function and its line, `+%N:%i> `; the sh, ksh and
	// bash presets put POSIX's back (untie_specials).
	_vars.insert_or_assign("PS4", variable{kZshPs4, false});
	// zsh's PROMPT, PROMPT2 and PROMPT4 are PS1, PS2 and PS4 by other names
	// (prompt_partner), which the sh, ksh and bash presets take away again. An
	// inherited PROMPT names the prompt, as it does in zsh.
	// Named, so that the order file can lay it with a start's other tables (#418).
	static constexpr std::string_view kPosixPrompts[] = {"PS1", "PS2", "PS4"};
	for (const std::string_view posix : kPosixPrompts) {
		std::string_view zsh;
		(void)write_hooks::prompt_partner(posix, zsh);
		if (const variable* inherited = _vars.find(zsh); inherited != nullptr) {
			const tl::string text{inherited->value.view()};
			_vars.insert_or_assign(posix, variable{text.view(), false});
		} else {
			const tl::string text{_vars.find(posix)->value.view()};
			_vars.try_emplace(zsh, text.view(), false);
		}
	}
	// zsh's null commands, which the sh, ksh and bash presets take away again.
	_vars.try_emplace("NULLCMD", std::string_view{"cat"}, false);
	_vars.try_emplace("READNULLCMD", std::string_view{"more"}, false);

	// PWD, which #42 left to #46's author and #51 closed. POSIX 2.5.3 makes setting
	// it the SHELL's job at initialization: from the environment only when the
	// inherited value still names the current directory, and from getcwd otherwise.
	//
	// Doing neither cost twice over. `PWD=/etc lesh -c 'pwd; cd ..; pwd'` answered
	// /etc and then /, because a lie in the environment reached `pwd` AND became the
	// directory every later relative `cd` was joined onto; and `env -u PWD lesh -c
	// 'echo "[$PWD]"'` printed `[]`, where a script reading $PWD expects a pathname.
	//
	// The check is names_current_directory, whose whole point is that it is not a
	// string comparison - an inherited `/tmp` on a system where /tmp is a symlink to
	// /private/tmp is a LOGICAL pathname of this directory and is kept, which is what
	// #46's -L exists to maintain. Exported, as dash exports it, so a child shell
	// inherits the answer rather than recomputing a physical one.
	//
	// When getcwd cannot answer - the directory removed under the shell - nothing is
	// written: there is no better value than the inherited one, and replacing a
	// plausible pathname with an empty string would lose the last thing known.
	find_working_directory();

	//
	// LINENO is still deliberately NOT here, and now for a reason it can be proud
	// of rather than a deferral. It is not a constant to seed but a QUESTION about
	// where the shell is, answered in lookup() from the offset of the command
	// running - see set_command_origin. Seeding a value would need a write per
	// command, and lineno-p.tst's third assertion says why that write cannot be a
	// per-line counter: a multi-line expansion has to advance the number by the
	// lines it spans, which only a lookup from an offset can do (#76).

	// From here on this shell is where a diagnostic reports itself from (#61).
	bind_diagnostics(this);
}

shell_state::~shell_state() {
	if (zsh_opt::shell_flags == &_options.flags)
		zsh_opt::shell_flags = nullptr;
	if (shell_name::ascii_only.options == &_options.flags)
		shell_name::ascii_only = {};
	for (layer_frame& f : _layers)
		drop_zsh_tables(f.zsh);
	drop_zsh_tables(_zsh_tables);
	drop_disabled(_disabled);
	if (_bash_tables != nullptr)
		drop_bash_tables();
	drop_table_listings();
	sweep_retired_aliases();
	_aliases.for_each([&](std::string_view, alias_entry& entry) { free_alias_text(entry.text); });
	for (void* chunk = _alias_slabs; chunk != nullptr;) {
		void* const next = *static_cast<void**>(chunk);
		lesh::tl::free(chunk);
		chunk = next;
	}
	unbind_diagnostics(this);
}

namespace {

constexpr size_t kAliasSlabBlocks = 64;
// The chunk's own link, padded so every block keeps the header's alignment.
constexpr size_t kAliasSlabLink = 16;

// A free block's bytes are poisoned, so a tree still viewing a body the sweep
// let go of is a report under ASan, as it would be for a freed heap block.
void poison_alias_bytes(char* at, size_t size, bool poisoned) noexcept {
#if LESH_ALIAS_ASAN
	if (poisoned)
		ASAN_POISON_MEMORY_REGION(at, size);
	else
		ASAN_UNPOISON_MEMORY_REGION(at, size);
#else
	(void)at;
	(void)size;
	(void)poisoned;
#endif
}

} // namespace

shell_state::alias_text* shell_state::make_alias_text(std::string_view value) noexcept {
	const auto size = static_cast<uint32_t>(value.size());
	alias_text* made = nullptr;
	if (size > kAliasSlabText[1]) {
		made = static_cast<alias_text*>(lesh::tl::alloc(sizeof(alias_text) + size));
		if (made == nullptr)
			std::abort();
		made->capacity = size;
	} else {
		const size_t kind = size <= kAliasSlabText[0] ? 0 : 1;
		const size_t block = sizeof(alias_text) + kAliasSlabText[kind];
		if (_free_alias_text[kind] == nullptr) {
			char* const chunk =
				static_cast<char*>(lesh::tl::alloc(kAliasSlabLink + kAliasSlabBlocks * block));
			if (chunk == nullptr)
				std::abort();
			*reinterpret_cast<void**>(chunk) = _alias_slabs;
			_alias_slabs = chunk;
			for (size_t i = kAliasSlabBlocks; i-- > 0;) {
				auto* const free = reinterpret_cast<alias_text*>(chunk + kAliasSlabLink + i * block);
				free->next = _free_alias_text[kind];
				free->capacity = kAliasSlabText[kind];
				poison_alias_bytes(free->bytes(), kAliasSlabText[kind], true);
				_free_alias_text[kind] = free;
			}
		}
		made = _free_alias_text[kind];
		_free_alias_text[kind] = made->next;
		poison_alias_bytes(made->bytes(), made->capacity, false);
	}
	made->next = nullptr;
	made->size = size;
	if (size != 0)
		std::memcpy(made->bytes(), value.data(), size);
	return made;
}

void shell_state::free_alias_text(alias_text* text) noexcept {
	if (text == nullptr)
		return;
	if (text->capacity > kAliasSlabText[1]) {
		lesh::tl::free(text);
		return;
	}
	const size_t kind = text->capacity == kAliasSlabText[0] ? 0 : 1;
	poison_alias_bytes(text->bytes(), text->capacity, true);
	text->next = _free_alias_text[kind];
	_free_alias_text[kind] = text;
}

void shell_state::assign_alias(alias_entry& entry, std::string_view value) noexcept {
	// No tree can view a body no lookup was handed, so it is rewritten where it
	// fits - a batch re-set allocates nothing (#276). memmove: the caller's bytes
	// are its own, but nothing here needs to rely on that.
	if (!entry.lent && value.size() <= entry.text->capacity) {
		if (!value.empty())
			std::memmove(entry.text->bytes(), value.data(), value.size());
		entry.text->size = static_cast<uint32_t>(value.size());
		return;
	}
	alias_text* const fresh = make_alias_text(value);
	release_alias_text(entry);
	entry.text = fresh;
	entry.lent = false;
}

void shell_state::release_alias_text(alias_entry& entry) noexcept {
	if (entry.lent) {
		entry.text->next = _retired_aliases;
		_retired_aliases = entry.text;
	} else {
		free_alias_text(entry.text);
	}
	entry.text = nullptr;
}

void shell_state::sweep_retired_aliases() noexcept {
	while (_retired_aliases != nullptr) {
		alias_text* const next = _retired_aliases->next;
		free_alias_text(_retired_aliases);
		_retired_aliases = next;
	}
}

size_t shell_state::retired_alias_bodies() const noexcept {
	size_t count = 0;
	for (const alias_text* at = _retired_aliases; at != nullptr; at = at->next)
		++count;
	return count;
}

void shell_state::clear_aliases() noexcept {
	if (layer_depth() != 0) [[unlikely]]
		_aliases.for_each([&](std::string_view name, alias_entry&) { save_alias(name); });
	if (_suffix_aliases) [[unlikely]] {
		if (_packs_on != 0)
			set_packs(_packs_on & alias_packs::kWithoutAliases);
		for (const alias_row& row : aliases())
			(void)erase_alias(row.name);
		return;
	}
	_aliases.for_each([&](std::string_view, alias_entry& entry) { release_alias_text(entry); });
	_aliases.clear();
	_global_aliases = 0;
	if (_packs_on != 0) [[unlikely]]
		set_packs(_packs_on & alias_packs::kWithoutAliases);
}

namespace {

constexpr char kSuffixMark = '\x01';

tl::small_string suffix_key(std::string_view suffix) {
	tl::small_string key;
	key.push_back(kSuffixMark);
	key.append(suffix);
	return key;
}

} // namespace

void shell_state::set_suffix_alias(std::string_view suffix, std::string_view value) {
	_suffix_aliases = true;
	_rare_grammar |= suffix_aliases;
	set_alias(suffix_key(suffix).view(), value);
}

bool shell_state::unset_suffix_alias(std::string_view suffix) {
	return _suffix_aliases && unset_alias(suffix_key(suffix).view());
}

void shell_state::clear_suffix_aliases() {
	if (_suffix_aliases)
		for (const alias_row& row : aliases(alias_kind::suffix))
			(void)unset_suffix_alias(row.name);
}

bool shell_state::find_suffix_alias(std::string_view suffix, std::string_view& value) const {
	return _suffix_aliases && find_alias(suffix_key(suffix).view(), value);
}

bool shell_state::suffix_alias_of(std::string_view word, std::string_view& suffix,
                                  std::string_view& value) const {
	const size_t dot = word.rfind('.');
	if (!_suffix_aliases || dot == std::string_view::npos || dot == 0)
		return false;
	suffix = word.substr(dot + 1);
	return find_suffix_alias(suffix, value);
}

bool shell_state::lookup_suffix_alias(std::string_view word, std::string_view& text) const {
	std::string_view suffix;
	std::string_view value;
	if (!_suffix_aliases || !_options.on(zsh_opt::opt::aliases) ||
	    !suffix_alias_of(word, suffix, value))
		return false;
	// The command it becomes has no entry to live in; the parser's hold on the
	// retired texts keeps it while a tree views it.
	tl::string whole{value};
	whole.push_back(' ');
	whole.append(word);
	text = keep_text(whole.view());
	return true;
}

std::string_view shell_state::keep_text(std::string_view text) const {
	auto& self = const_cast<shell_state&>(*this);
	alias_text* const made = self.make_alias_text(text);
	made->next = self._retired_aliases;
	self._retired_aliases = made;
	return made->view();
}

void shell_state::set_alias(std::string_view name, std::string_view value) {
	note_pid_name(value);
	note_alias_write(name);
	if (syntax::is_reserved_word(name) ||
	    (!name.empty() && std::string_view{";&|<>("}.find(name[0]) != std::string_view::npos))
		_rare_grammar |= token_aliases;
	if (alias_entry* const found = _aliases.find(name))
		assign_alias(*found, value);
	else
		(void)_aliases.try_emplace(name, make_alias_text(value), origin{});
}

void shell_state::set_alias(std::string_view name, std::string_view value, origin where,
                            size_t still_to_come) {
	note_pid_name(value);
	note_alias_write(name);
	// A re-set rewrites the body it has when the new value fits and no parse was
	// handed it: zero allocations (#276). A new name is built in its slot,
	// name and value each copied once from the caller's bytes. `still_to_come`
	// sizes the index once for the whole batch; a reserve never shrinks.
	if (alias_entry* const found = _aliases.find(name)) {
		assign_alias(*found, value);
		found->where = where;
		return;
	}
	_aliases.reserve(_aliases.size() + 1 + still_to_come);
	(void)_aliases.try_emplace(name, make_alias_text(value), where);
}

void shell_state::reserve_variables(size_t more) { _vars.reserve(_vars.size() + more); }
void shell_state::reserve_aliases(size_t more) { _aliases.reserve(_aliases.size() + more); }

shell_state::origin shell_state::make_origin(std::string_view file, uint32_t line) {
	if (file.empty())
		return {0, line};
	// Newest first: one config file interns its name once and every later call
	// from it matches on the first comparison.
	for (size_t i = _origin_files.size(); i-- > 0;)
		if (_origin_files[i] == file)
			return {static_cast<uint32_t>(i + 1), line};
	_origin_files.emplace_back(file);
	return {static_cast<uint32_t>(_origin_files.size()), line};
}

std::string_view shell_state::function_file(const function_definition& def) const noexcept {
	return def.owner == nullptr ? std::string_view{} : origin_file(origin{def.owner->file(), 0});
}

std::string_view shell_state::origin_file(origin where) const noexcept {
	if (where.file == 0 || where.file > _origin_files.size())
		return {};
	return _origin_files[where.file - 1];
}

// `vi` and `emacs` select ONE keymap, so turning either on turns the other off,
// as in bash and zsh. Turning one off leaves the other alone (zsh: `set +o
// emacs` leaves both off). Every writer of a row goes through here.
static void write_option(shell_state::options& o, bool shell_state::options::*field,
                         bool enable) noexcept {
	o.*field = enable;
	if (!enable)
		return;
	if (field == &shell_state::options::vi)
		o.emacs = false;
	else if (field == &shell_state::options::emacs)
		o.vi = false;
}

shell_state::origin shell_state::variable_origin(std::string_view name) const {
	const auto it = _vars.find(name);
	return it == nullptr ? origin{} : it->where;
}

shell_state::origin shell_state::alias_origin(std::string_view name) const {
	const alias_entry* const found = _aliases.find(name);
	return found == nullptr ? origin{} : found->where;
}

shell_state::origin shell_state::option_origin(std::string_view name) const {
	const auto& table = option_table();
	for (size_t i = 0; i < table.size(); ++i)
		if (!table[i].name.empty() && table[i].name == name)
			return _option_origins[i];
	return {};
}

const char* shell_state::lane_command(std::string_view name, std::string_view path_value) {
	if (_lane_generation != _commands.generation()) {
		_lane_commands.clear();
		_lane_generation = _commands.generation();
	}
	if (const char* const hit = _lane_commands.find(name, path_value)) {
		if (::access(hit, F_OK) == 0)
			return hit;
		(void)_lane_commands.forget(name, path_value);
	}
	const command_hash::entry* const found = _lane_commands.remember(name, path_value, false);
	return found == nullptr ? nullptr : found->path.c_str();
}

bool shell_state::set_option(std::string_view name, bool enable, origin where) {
	const auto& table = option_table();
	for (size_t i = 0; i < table.size(); ++i) {
		if (!table[i].name.empty() && table[i].name == name) {
			note_option_write();
			write_option(_options, table[i].field, enable);
			_option_origins[i] = where;
			return true;
		}
	}
	return false;
}

bool shell_state::unset_alias(std::string_view name) {
	const bool shown = _pack_letters != 0 && shown_pack_row(name) != alias_packs::kNone;
	const bool had = erase_alias(name);
	// A PACK TURNED ON LATER does not bring it back, so a prompt's shell notes a name
	// of any pack. A script has none (lesh.plugins is init.lua's).
	if ((_packs_on != 0 || _interactive) && alias_packs::may_have(alias_packs::kLetters, name))
		hide_pack_row(alias_packs::find(name));
	return had || shown;
}

bool shell_state::erase_alias(std::string_view name) {
	note_alias_write(name);
	alias_entry* const found = _aliases.find(name);
	if (found == nullptr)
		return false;
	_global_aliases -= found->global ? 1 : 0;
	release_alias_text(*found);
	_aliases.erase(found);
	return true;
}

// --- the alias packs (#519) ----------------------------------------------------

void shell_state::set_packs(uint16_t on) noexcept {
	const uint16_t was = std::exchange(_packs_on, on);
	_pack_letters = alias_packs::letters_of(on);
	bool wanted = false;
	for (size_t p = 0; p < alias_packs::kPacks; ++p)
		wanted = wanted || (pack_is_on(p) && alias_packs::pack(p).wants_functions);
	show_pack_builtins(wanted);
	if (((was ^ on) & alias_packs::kWithoutAliases) != 0 && _pack_host != nullptr)
		_pack_host->changed(_pack_host->self, was);
}

abbreviation_table& shell_state::change_abbreviations() {
	if (_abbreviations == nullptr)
		_abbreviations = tl::make_unique<abbreviation_table>();
	return *_abbreviations;
}

void shell_state::abbreviations_changed() noexcept {
	if (_abbreviations != nullptr && _abbreviations->empty())
		_abbreviations.reset();
	if (_pack_host != nullptr)
		_pack_host->abbreviated(_pack_host->self);
}

bool shell_state::pack_row_hidden(size_t row) const noexcept {
	return std::find(_packs_hidden.begin(), _packs_hidden.end(), row) != _packs_hidden.end();
}

void shell_state::hide_pack_row(size_t row) {
	if (row != alias_packs::kNone && !pack_row_hidden(row))
		_packs_hidden.push_back(static_cast<uint16_t>(row));
}

bool shell_state::pack_row_shows(size_t row) const noexcept {
	const alias_packs::row_info one = alias_packs::row(row);
	return pack_is_on(one.pack) && !pack_row_hidden(row) && _functions.find(one.name) == nullptr &&
	       registered_builtin(one.name) == nullptr;
}

size_t shell_state::shown_pack_row(std::string_view name) const noexcept {
	if (!alias_packs::may_have(_pack_letters, name))
		return alias_packs::kNone;
	const size_t row = alias_packs::find(name);
	return row != alias_packs::kNone && pack_row_shows(row) ? row : alias_packs::kNone;
}

[[gnu::noinline]] bool shell_state::find_pack_alias(std::string_view name,
                                                    std::string_view& value) const noexcept {
	const size_t row = shown_pack_row(name);
	if (row == alias_packs::kNone)
		return false;
	// The program's own bytes: no parse can outlive them.
	value = alias_packs::row(row).text;
	return true;
}

shell_state::pack_marks shell_state::forget_packs() {
	pack_marks was;
	was.on = _packs_on;
	was.hidden = std::move(_packs_hidden);
	_packs_hidden.clear();
	for (size_t i = 0; i < _packs_hidden_by_rc && i < was.hidden.size(); ++i)
		_packs_hidden.push_back(was.hidden[i]);
	if (_packs_on != 0)
		set_packs(0);
	return was;
}

void shell_state::restore_packs(pack_marks marks) noexcept {
	_packs_hidden = std::move(marks.hidden);
	set_packs(marks.on);
}

bool shell_state::gives_way_to_function(std::string_view value) const noexcept {
	return _packs_on != 0 && alias_packs::owns(value);
}

void shell_state::set_alias_global(std::string_view name, bool global) noexcept {
	note_alias_write(name);
	alias_entry* const found = _aliases.find(name);
	if (found == nullptr || found->global == global)
		return;
	found->global = global;
	if (global)
		++_global_aliases;
	else
		--_global_aliases;
}

bool shell_state::alias_is_global(std::string_view name) const noexcept {
	const alias_entry* const found = _aliases.find(name);
	return found != nullptr && found->global;
}

bool shell_state::lookup_global_alias(std::string_view name, std::string_view& value) const {
	if (!has_global_aliases())
		return false;
	const alias_entry* const found = _aliases.find(name);
	if (found == nullptr || !found->global)
		return false;
	value = found->value();
	found->lent = true;
	return true;
}

tl::vector<shell_state::alias_row> shell_state::aliases(alias_kind kind) const {
	tl::vector<alias_row> rows;
	rows.reserve(_aliases.size());
	_aliases.for_each([&](std::string_view name, const alias_entry& entry) {
		if (_suffix_aliases) [[unlikely]] {
			if (name.starts_with(kSuffixMark) != (kind == alias_kind::suffix))
				return;
			if (kind == alias_kind::suffix)
				name.remove_prefix(1);
		} else if (kind == alias_kind::suffix) {
			return;
		}
		rows.push_back({name, entry.value()});
		entry.lent = true;
	});
	if (_packs_on != 0 && kind == alias_kind::command) [[unlikely]]
		for (size_t row = 0; row < alias_packs::rows(); ++row)
			if (const alias_packs::row_info one = alias_packs::row(row);
			    pack_row_shows(row) && _aliases.find(one.name) == nullptr)
				rows.push_back({one.name, one.text});
	std::sort(rows.begin(), rows.end(),
	          [](const alias_row& a, const alias_row& b) { return a.name < b.name; });
	return rows;
}

tl::vector<std::string_view> shell_state::function_names() const {
	tl::vector<std::string_view> names;
	names.reserve(_functions.size());
	_functions.for_each(
		[&](std::string_view name, const function_definition&) { names.push_back(name); });
	std::sort(names.begin(), names.end());
	return names;
}

bool shell_state::lookup_alias(std::string_view name, std::string_view& value) const {
	return _options.on(zsh_opt::opt::aliases) && find_alias(name, value);
}

bool shell_state::lookup_token_alias(std::string_view name, std::string_view& value,
                                     bool anywhere) const {
	static constexpr auto posix = static_cast<size_t>(zsh_opt::row("posixaliases"));
	const alias_entry* const found = _aliases.find(name);
	if (found == nullptr || (anywhere && !found->global) || zsh_option_on(posix) || !_options.on(zsh_opt::opt::aliases))
		return false;
	value = found->value();
	found->lent = true;
	return true;
}

bool shell_state::loops_end_with_end() const noexcept {
	static constexpr auto junkie = static_cast<size_t>(zsh_opt::row("cshjunkieloops"));
	return zsh_option_on(junkie);
}

bool shell_state::aliases_name_functions() const noexcept {
	static constexpr auto allowed = static_cast<size_t>(zsh_opt::row("aliasfuncdef"));
	return zsh_option_on(allowed);
}

bool shell_state::find_alias(std::string_view name, std::string_view& value) const {
	// Without a pack this test is all that the packs cost.
	if (_pack_letters != 0) [[unlikely]]
		return find_alias_or_packs(name, value);
	return find_own_alias(name, value);
}

inline bool shell_state::find_own_alias(std::string_view name, std::string_view& value) const {
	const alias_entry* const found = _aliases.find(name);
	if (found == nullptr)
		return false;
	value = found->value();
	found->lent = true;
	return true;
}

[[gnu::noinline]] bool shell_state::find_alias_or_packs(std::string_view name, std::string_view& value) const {
	if (!alias_packs::may_have(_pack_letters, name)) [[likely]]
		return find_own_alias(name, value);
	return find_own_alias(name, value) || find_pack_alias(name, value);
}

void shell_state::define_function(std::string_view name, const syntax::tree& t,
                                  syntax::node_index body, uint32_t sticky) {
	note_function_write(name);
	_hook_functions |= hook_bit(name);
	// zsh's TRAPxxx: the definition is the trap, saved first as `trap` saves -
	// unless it is an autoload stub's loading, which changes no trap.
	int trap_signo = name.starts_with("TRAP") ? trap_function_condition(name) : -1;
	// dash has no DEBUG trap, so under sh TRAPDEBUG is a function and no more.
	if (trap_signo == kDebugTrap && _emulation.shell == emulation::sh) [[unlikely]]
		trap_signo = -1;
	if (trap_signo >= 0) [[unlikely]] {
		const function_definition* stub = _functions.find(name);
		if (stub != nullptr && (stub->flags & function_undefined) != 0 &&
		    _signals.is_function_trap(trap_signo))
			trap_signo = -1;
		else if (note_trap_change(trap_signo))
			return;
	}
	function_definition fresh{syntax::owned_subtree::copy(t, body, lines_over(t.source()))};
	fresh.sticky = static_cast<uint16_t>(sticky);
	if (names_own_pid(fresh.owner->text())) [[unlikely]]
		fresh.flags = function_reads_pid;
	// For `whence -v`. The shell's own text keeps one name for good, so only its
	// first function interns it. A line typed at a prompt or read from stdin has
	// no file.
	if (!_origin_file.empty()) {
		if (like_zsh() || _emulation.shell == emulation::bash)
			fresh.owner->set_file(make_origin(_origin_file, 0).file);
	} else if (_own_file != 0) {
		fresh.owner->set_file(_own_file);
	} else if (like_zsh() && !(_interactive || _reads_stdin)) {
		_own_file = make_origin(zsh_origin_file(), 0).file;
		fresh.owner->set_file(_own_file);
	}
	_function_listing.fresh = false;
	const auto [entry, made] = _functions.try_emplace(name, std::move(fresh));
	if (!made) {
		drop_function(*entry);
		*entry = std::move(fresh);
	}
	if (trap_signo >= 0) [[unlikely]] {
		_signals.set_function_trap(trap_signo);
		if (trap_signo == SIGCHLD)
			note_sigchld_trap();
		if (trap_signo == kExitTrap && !_options.on(zsh_opt::opt::posixtraps))
			_signals.set_exit_level(scope_level());
	}
}

void shell_state::set_function_file(std::string_view name, std::string_view file) {
	if (function_definition* const found = _functions.find(name); found != nullptr)
		found->owner->set_file(file.empty() ? 0 : make_origin(file, 0).file);
}

void shell_state::uncount_header_line(std::string_view name) {
	if (function_definition* const found = _functions.find(name); found != nullptr)
		found->owner->set_first_line(found->tree->first_line() - 1);
}

bool shell_state::set_function_flags(std::string_view name, uint16_t set, uint16_t clear) {
	note_function_write(name);
	function_definition* const found = _functions.find(name);
	if (found == nullptr)
		return false;
	found->flags = static_cast<uint16_t>((found->flags & ~clear) | set);
	_function_listing.fresh = false;
	return true;
}

bool shell_state::functions_parameter_live() const {
	return computed_parameter_live("functions");
}


bool shell_state::computed_parameter_live(std::string_view name) const {
	const emulation e = _emulation.shell;
	return (e == emulation::zsh || e == emulation::lesh || e == emulation::ksh ||
	        e == emulation::csh) &&
	       has_no_value(name);
}

void shell_state::show_module_parameter(std::string_view name, char kind, bool on) {
	if (name == "sysparams") {
		_pid_in_table = on;
		// The ones defined before the module was loaded.
		if (on)
			_functions.for_each([&](std::string_view, function_definition& one) {
				if (names_own_pid(one.owner->text()))
					one.flags |= function_reads_pid;
			});
	}
	// Under a function's own variable of the name, it goes from there.
	if (!on && _vars.layers() == 0)
		for (shadowed& record : _shadowed)
			if (record.existed && !record.saved.assigned &&
			    record.saved.display == (hidden | hide_value) && name_of(record) == name) {
				record.existed = record.had_extra = false;
				record.saved = variable{};
			}
	if (variable* const old = _vars.find(name); old != nullptr) {
		if (on || old->assigned)
			return;
		old->readonly = false;
		(void)unset(name);
		return;
	}
	if (!on)
		return;
	variable* const v = _vars.try_emplace(name, std::string_view{}, false, false, false).first;
	v->display = hidden | hide_value;
	if (kind != 0) {
		if (kind != 'i')
			set_numeric_format(name, kind, 0);
		(void)change_attributes(name, attr_integer, 0, 0);
	}
	if (name != "langinfo")
		mark_readonly(name);
}

// Built at every read: an option write is far more common than a read of
// this, and keeping it fresh would cost every write.
const shell_state::function_listing& shell_state::options_listing() const {
	function_listing& l = _option_listing;
	l.keys.clear();
	l.key_ends.clear();
	l.values.clear();
	l.value_ends.clear();
	for (size_t row = 0; row < zsh_opt::kRowCount; ++row) {
		const std::string_view name = zsh_opt::at(row).name;
		l.keys.append(name);
		l.key_ends.push_back(static_cast<uint32_t>(l.keys.size()));
		l.values.append(query_option(*this, name) == option_query::on ? "on" : "off");
		l.value_ends.push_back(static_cast<uint32_t>(l.values.size()));
	}
	return l;
}

const shell_state::function_listing& shell_state::functions_listing() const {
	function_listing& l = _function_listing;
	if (l.fresh)
		return l;
	l.keys.clear();
	l.key_ends.clear();
	l.values.clear();
	l.value_ends.clear();
	for (const std::string_view name : function_names()) {
		l.keys.append(name);
		l.key_ends.push_back(static_cast<uint32_t>(l.keys.size()));
		append_function_text(l.values, *_functions.find(name));
		l.value_ends.push_back(static_cast<uint32_t>(l.values.size()));
	}
	l.fresh = true;
	return l;
}

// What `$functions[name]` holds for `def`.
void shell_state::append_function_text(tl::string& out, const function_definition& def) {
	// An autoload stub's text is its one command, unindented, as zsh's.
	const bool stub = (def.flags & function_undefined) != 0;
	const size_t from = out.size();
	syntax::deparse_body(out, *def.tree, def.body, stub ? 0 : 1);
	// zsh's text here has neither `-z` nor `-k`.
	constexpr std::string_view kStub = "builtin autoload -X";
	const std::string_view text = out.view().substr(from);
	if (!stub || !text.starts_with(kStub))
		return;
	tl::string rest;
	bool letters = true;
	for (const char c : text.substr(kStub.size())) {
		letters = letters && c != ' ' && c != '\n';
		if (!letters || (c != 'z' && c != 'k'))
			rest.push_back(c);
	}
	out.resize(from + kStub.size());
	out.append(rest.view());
}

// `functions[name]=body`: the text is parsed as a function's body and the
// function defined from it, as zsh's setfunction does. A body that does not
// parse leaves the function as it was and says so; the assignment still
// succeeds, as in zsh.
bool shell_state::set_function_text(std::string_view name, std::string_view body, bool append) {
	tl::string text{"f() {\n"};
	if (append) {
		if (const function_definition* const def = _functions.find(name); def != nullptr)
			append_function_text(text, *def);
	}
	text.append(body);
	text.append("\n}");
	tl::buffer_pool pool{BUFFER_POOL_SIZE};
	const alias_hold hold{*this};
	const syntax::tree t = syntax::parse(pool, text, this);
	syntax::node_index at = t.has_errors() ? syntax::no_node : t.root();
	while (at != syntax::no_node && t[at].kind != syntax::node_kind::function_definition) {
		const syntax::node& n = t[at];
		at = n.children_count == 1 ? t.child_of(n, 0) : syntax::no_node;
	}
	if (at == syntax::no_node || t[at].children_count == 0) {
		report("%.*s: invalid function definition", static_cast<int>(name.size()), name.data());
		return true;
	}
	define_function(name, t, t.child_of(t[at], 0), _sticky);
	set_function_file(name, {});  // zsh: from no file
	return true;
}

const shell_state::function_definition*
shell_state::lookup_function(std::string_view name) const {
	// Asked of every command name: a script with no functions pays one test,
	// not a hash (name_table::find also checks, after hashing).
	if (_functions.empty())
		return nullptr;
	return _functions.find(name);
}

void shell_state::unset_function(std::string_view name) {
	if (function_definition* found = _functions.find(name)) {
		if (layer_depth() != 0) [[unlikely]] {
			save_function(name);
			found = _functions.find(name);
		}
		// A TRAPxxx going takes its trap with it, saved first as `trap` saves.
		const int trap_signo = name.starts_with("TRAP") ? trap_function_condition(name) : -1;
		const bool trap = trap_signo >= 0 && _signals.is_function_trap(trap_signo);
		if (trap) [[unlikely]] {
			if (note_trap_change(trap_signo))
				return;
			found = _functions.find(name);
		}
		_function_listing.fresh = false;
		drop_function(*found);
		_functions.erase(found);
		_hook_functions &= static_cast<std::uint8_t>(~hook_bit(name));
		if (trap) [[unlikely]]
			_signals.reset(trap_signo);
	}
}

// The zsh hook function a name is, as its bit; zero for every other name.
std::uint8_t shell_state::hook_bit(std::string_view name) noexcept {
	if (name == "preexec")
		return static_cast<std::uint8_t>(hook_function::preexec);
	if (name == "precmd")
		return static_cast<std::uint8_t>(hook_function::precmd);
	if (name == "chpwd")
		return static_cast<std::uint8_t>(hook_function::chpwd);
	if (name == "periodic")
		return static_cast<std::uint8_t>(hook_function::periodic);
	if (name == "zshexit")
		return static_cast<std::uint8_t>(hook_function::zshexit);
	if (name == "zsh_directory_name")
		return static_cast<std::uint8_t>(hook_function::zsh_directory_name);
	return 0;
}

std::string_view shell_state::hook_name(hook_function which) noexcept {
	switch (which) {
		case hook_function::preexec: return "preexec";
		case hook_function::precmd: return "precmd";
		case hook_function::chpwd: return "chpwd";
		case hook_function::periodic: return "periodic";
		case hook_function::zshexit: return "zshexit";
		case hook_function::zsh_directory_name: return "zsh_directory_name";
	}
	return {};
}

// --- hooks (#260) -------------------------------------------------------------

std::int32_t shell_state::add_hook(std::uint32_t event, lesh_hook_fn fn, void* userdata,
                                   std::uint64_t& id_out) {
	if (note_unscoped(unscoped::hook))
		return LESH_ERR_REFUSED;
	if (event >= kHookEvents)
		return LESH_ERR_NOTFOUND;
	if (fn == nullptr)
		return LESH_ERR_INVAL;
	id_out = _next_hook_id++;
	_hooks.push_back(hook_row{event, fn, userdata, id_out});
	++_hook_counts[event];
	return LESH_OK;
}

bool shell_state::remove_hook(std::uint64_t id) noexcept {
	if (note_unscoped(unscoped::hook))
		return false;
	for (hook_row& row : _hooks) {
		if (row.id != id || row.fn == nullptr)
			continue;
		row.fn = nullptr;
		--_hook_counts[row.event];
		_hooks_removed = true;
		// NOT ERASED MID-DISPATCH: `run_hooks` walks by index, and a subscriber
		// that unsubscribes itself must not shift the row after it into its place.
		if (_hook_depth == 0)
			compact_hooks();
		return true;
	}
	return false;
}

void shell_state::compact_hooks() noexcept {
	std::size_t kept = 0;
	for (const hook_row& row : _hooks)
		if (row.fn != nullptr)
			_hooks[kept++] = row;
	_hooks.resize(kept);
	_hooks_removed = false;
}

void shell_state::run_hooks(const lesh_hook_event& event) {
	if (!hooked(event.event))
		return;
	if (note_unscoped(unscoped::hook))
		return;
	++_hook_depth;
	// BY INDEX AND UP TO THE SIZE AT THE START: one added now runs from the next
	// event, and a push that reallocates cannot invalidate a reference held here.
	const std::size_t count = _hooks.size();
	for (std::size_t i = 0; i < count; ++i) {
		const hook_row row = _hooks[i];
		if (row.fn != nullptr && row.event == event.event)
			row.fn(abi_handle(*this), &event, row.userdata);
	}
	if (--_hook_depth == 0 && _hooks_removed)
		compact_hooks();
}

void shell_state::drop_function(function_definition& old) noexcept {
	// A body a running call still holds is the CALL's to forget, when it lets go -
	// see tree_walking_executor::try_run_function.
	if (old.last_reference())
		forget_source(old.tree->source());
}

size_t shell_state::function_storage_bytes() const noexcept {
	size_t total = 0;
	_functions.for_each([&](std::string_view, const function_definition& definition) {
		total += definition.owner->bytes();
	});
	return total;
}

bool shell_state::positional_at(size_t index, std::string_view& out) const {
	if (index == 0 || index > _positional.size())
		return false;
	out = _positional[index - 1];
	return true;
}

namespace {

enum class computed : uint8_t {
	none, random, seconds, ostype, host, machtype, vendor, cputype, username, logname, status,
	argc, oldpwd, epochseconds, epochrealtime, home, shellopts, bashopts,
	shell, bash_command, eval_context, subshell, bash_path, bash_pid, bash_argv0, srandom,
	bash_version, bash_machtype, zsh_version, lesh_version, columns, lines, histcmd,
	zsh_name, zsh_patchlevel, tty, tty_idle, comp_wordbreaks, histchars
};
static_assert(static_cast<unsigned>(computed::histchars) < 64);  // a bit each in computed_parameters::unset

struct computed_row { std::string_view name; computed what; uint8_t shells; };
constexpr uint8_t kZshHas = 1, kBashHas = 2;

// $BASH_VERSINFO in the bash preset, but for the machine at its end: the
// release whose features scripts may ask for by number, and `lesh` where bash
// has `release`. $BASH_VERSION is the same as one text.
constexpr std::string_view kBashVersion[] = {"5", "2", "0", "1", "lesh"};
// The zsh whose features lesh has (#486). $LESH_VERSION beside it tells a file
// that this is lesh.
constexpr std::string_view kZshVersion = "5.9";
// $histchars until somebody sets it: the `!` and the `^` of history expansion,
// and the `#` of a comment.
constexpr std::string_view kHistoryCharacters = "!^#";
constexpr computed_row kComputedRows[] = {
	{"RANDOM", computed::random, kZshHas | kBashHas}, {"SECONDS", computed::seconds, kZshHas | kBashHas},
	{"OSTYPE", computed::ostype, kZshHas | kBashHas}, {"HOST", computed::host, kZshHas},
	{"HOSTNAME", computed::host, kBashHas}, {"MACHTYPE", computed::machtype, kZshHas},
	{"VENDOR", computed::vendor, kZshHas}, {"CPUTYPE", computed::cputype, kZshHas},
	{"HOSTTYPE", computed::cputype, kBashHas}, {"USERNAME", computed::username, kZshHas},
	{"LOGNAME", computed::logname, kZshHas}, {"status", computed::status, kZshHas},
	{"ARGC", computed::argc, kZshHas}, {"OLDPWD", computed::oldpwd, kZshHas},
	{"HOME", computed::home, kZshHas}, {"EPOCHSECONDS", computed::epochseconds, kZshHas | kBashHas},
	{"EPOCHREALTIME", computed::epochrealtime, kZshHas | kBashHas},
	{"SHELLOPTS", computed::shellopts, kBashHas}, {"BASHOPTS", computed::bashopts, kBashHas},
	{"ZSH_EVAL_CONTEXT", computed::eval_context, kZshHas},
	{"ZSH_SUBSHELL", computed::subshell, kZshHas},
	{"SHELL", computed::shell, kBashHas}, {"BASH_COMMAND", computed::bash_command, kBashHas},
	{"BASH", computed::bash_path, kBashHas}, {"BASHPID", computed::bash_pid, kBashHas},
	{"BASH_SUBSHELL", computed::subshell, kBashHas}, {"BASH_ARGV0", computed::bash_argv0, kBashHas},
	{"SRANDOM", computed::srandom, kBashHas}, {"BASH_VERSION", computed::bash_version, kBashHas},
	{"MACHTYPE", computed::bash_machtype, kBashHas}, {"HISTCMD", computed::histcmd, kZshHas | kBashHas},
	{"ZSH_VERSION", computed::zsh_version, kZshHas}, {"LESH_VERSION", computed::lesh_version, kZshHas},
	{"ZSH_NAME", computed::zsh_name, kZshHas}, {"ZSH_PATCHLEVEL", computed::zsh_patchlevel, kZshHas},
	{"COLUMNS", computed::columns, kZshHas}, {"LINES", computed::lines, kZshHas},
	{"TTY", computed::tty, kZshHas}, {"TTYIDLE", computed::tty_idle, kZshHas},
	{"COMP_WORDBREAKS", computed::comp_wordbreaks, kBashHas},
	{"histchars", computed::histchars, kZshHas}, {"HISTCHARS", computed::histchars, kZshHas},
};
constexpr name_filter kComputedNames = [] {
	name_filter names;
	for (const computed_row& r : kComputedRows)
		names.add(r.name);
	return names;
}();

// What the shell shows and nothing may write, in zsh. Asked where a write makes
// a new variable, so one with an entry - a function's `local status` - is the
// function's own.
constexpr std::string_view kReadonlyScalars[] = {"ARGC", "HISTCMD", "LINENO", "TTYIDLE", "ZSH_EVAL_CONTEXT",
                                                 "ZSH_SUBSHELL", "status"};
constexpr name_filter kReadonlyShown = [] {
	name_filter names;
	for (const std::string_view name : kReadonlyScalars)
		names.add(name);
	for (const std::string_view name :
	     {"funcstack", "functrace", "funcfiletrace", "funcsourcetrace", "zsh_eval_context", "zsh_scheduled_events",
	      "historywords", "reswords", "dis_reswords"})
		names.add(name);
	return names;
}();

// The ones a write reaches.
constexpr name_filter kAssignedComputed = [] {
	name_filter names;
	for (const std::string_view name : {"RANDOM", "SECONDS", "BASHPID", "BASH_SUBSHELL", "BASH_ARGV0", "SRANDOM"})
		names.add(name);
	return names;
}();

// Which one `name` is under `shell`: dash has none of them.
[[gnu::cold, gnu::noinline]] computed computed_named(std::string_view name, emulation shell) noexcept {
	const uint8_t mine = shell == emulation::sh ? 0 : shell == emulation::bash ? kBashHas : kZshHas;
	for (const computed_row& r : kComputedRows)
		if (r.name == name && (r.shells & mine) != 0)
			return r.what;
	return computed::none;
}

} // namespace

bool shell_state::lookup(std::string_view name, std::string_view& value) const {
	// THE LINE BEING EDITED, FIRST (#186), and only where there is a line editor.
	// Before the table, because the console's answer is the whole answer: while a
	// bound function runs the four names are the buffer, and at any other moment
	// of an interactive shell they are unset - never a stale copy somebody
	// assigned once.
	if (_editor_console != nullptr) {
		editor_console::variable which{};
		if (editor_console::variable_named(name, which))
			return _editor_console->read(which, value);
	}
	const auto it = _vars.find(name);
	// An entry that holds nothing but a readonly flag - `readonly x` on an unset x -
	// is ABSENT to every reader: `${x-unset}` says unset in dash too, and reporting
	// it as an empty string would make `set -u` accept it.
	if (it != nullptr && it->assigned) {
		// An Array is not a scalar, and every caller of this asks a scalar
		// question (#283).
		if (it->array_slot != 0)
			return false;
		value = it->value;
		return true;
	}
	return lookup_missing(name, value);
}

// lookup() for a name with no value of its own. Out of line, so that a hit has a
// small frame to set up.
bool shell_state::lookup_missing(std::string_view name, std::string_view& value) const {
	if (_vars.references() && is_reference(name)) [[unlikely]]
		return lookup_reference(name, value);
	// `LINENO` LAST, so an explicit assignment wins (#76). POSIX says the shell
	// sets it, not that the shell owns it, and dash agrees: `LINENO=99; echo
	// $LINENO` prints 99. Answering it before the map would make the variable
	// writable and the write invisible, which is worse than either answer.
	//
	// Answered HERE rather than seeded at startup because it is not a value, it is
	// a QUESTION about where the shell is - see set_command_origin. Seeding it
	// would need a write per command for a number almost no script reads, and the
	// yash file's third assertion says why a per-line counter cannot be that write.
	//
	// Not in the map also means NOT EXPORTED, which is what dash does: `env` in a
	// dash script lists no LINENO.
	if (name == "LINENO") {
		// Zero means no command is running - startup, or the shell's own command
		// line. POSIX leaves LINENO unspecified outside a script or function, and
		// reporting ABSENT there is what lets `${LINENO-x}` say so.
		if (_origin == nullptr && _lineno_pin.line == 0)
			return false;
		const auto [end, ec] = std::to_chars(_lineno_digits.data(),
		                                     _lineno_digits.data() + _lineno_digits.size(),
		                                     lineno());
		if (ec != std::errc{})
			return false;
		value = std::string_view{_lineno_digits.data(),
		                         static_cast<size_t>(end - _lineno_digits.data())};
		return true;
	}
	if (name.size() == 1) {
		if (name[0] != '!' || !like_zsh())
			return false;
		value = "0";  // zsh's, before any job
		return true;
	}
	return kComputedNames.may_have(name) && lookup_computed(name, value);
}

// The terminal's columns and rows, zeros without one: a terminal on 0 to 2, or
// the one the process belongs to, as zsh asks.
[[gnu::cold, gnu::noinline]] static std::pair<unsigned, unsigned> terminal_measure() noexcept {
	winsize size{};
	for (const int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
		if (::ioctl(fd, TIOCGWINSZ, &size) == 0)
			return {size.ws_col, size.ws_row};
	const int fd = ::open("/dev/tty", O_RDONLY | O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return {0, 0};
	(void)::ioctl(fd, TIOCGWINSZ, &size);
	(void)::close(fd);
	return {size.ws_col, size.ws_row};
}

bool shell_state::lookup_computed(std::string_view name, std::string_view& value) const {
	const computed what = computed_named(name, current_emulation().shell);
	if (what == computed::none || (_computed.unset >> static_cast<unsigned>(what) & 1u) != 0)
		return false;
	// zsh's are zsh/datetime's.
	const bool of_module = like_zsh() && (what == computed::epochseconds || what == computed::epochrealtime);
	if (of_module && !module_parameter_on(name))
		return false;
	char* const text = _computed_text.data();
	const size_t room = _computed_text.size();
	int length = -1;
	switch (what) {
		case computed::none: return false;
		case computed::random: {
			// xorshift, never 0. Seeded by the shell's start and `$$` when nobody
			// assigned a seed, and not by the asking process: every `$( )` of a
			// shell that has not asked starts from the same number, as in zsh. In
			// bash a subshell has numbers of its own, whatever the seed (#471).
			uint32_t x = _computed.random;
			if (_computed.random_level != open_subshells() && !like_zsh() &&
			    ::getentropy(&x, sizeof x) == 0) {
				_computed.random_level = open_subshells();
				x |= 1u;
			} else if (x == 0)
				x = (static_cast<uint32_t>(_computed.started) ^
				     (static_cast<uint32_t>(_pid) * 2654435761u)) | 1u;
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			_computed.random = x;
			length = std::snprintf(text, room, "%u", (x >> 8) & 0x7FFFu);
			break;
		}
		case computed::seconds: {
			const int64_t passed = monotonic_nanoseconds() - _computed.started;
			length = _computed.seconds_digits < 0
			             ? std::snprintf(text, room, "%lld",
			                             static_cast<long long>(passed / 1'000'000'000))
			             : std::snprintf(text, room, "%.*f", _computed.seconds_digits,
			                             static_cast<double>(passed) / 1e9);
			break;
		}
		case computed::zsh_version: value = kZshVersion; return true;
		case computed::lesh_version: value = LESH_VERSION; return true;
		case computed::zsh_name: value = "zsh"; return true;
		case computed::comp_wordbreaks: value = kWordBreaks; return true;
		case computed::histchars: value = kHistoryCharacters; return true;
		// A zsh built from a release says `zsh-5.9-0-g` and its commit.
		case computed::zsh_patchlevel: value = "zsh-5.9-0-g73d3173"; return true;
		case computed::columns:
		case computed::lines: {
			const auto [columns, lines] = terminal_measure();
			length = std::snprintf(text, room, "%u", what == computed::columns ? columns : lines);
			break;
		}
		case computed::bash_version:
			length = std::snprintf(text, room, "%s.%s.%s(%s)-%s", kBashVersion[0].data(),
			                       kBashVersion[1].data(), kBashVersion[2].data(),
			                       kBashVersion[3].data(), kBashVersion[4].data());
			break;
		case computed::bash_machtype: {
			std::string_view os;
			utsname system{};
			if (::uname(&system) != 0 || !lookup_computed("OSTYPE", os))
				return false;
			const tl::small_string kind{os};
#if defined(__linux__)
			length = std::snprintf(text, room, "%s-pc-%s", system.machine, kind.c_str());
#else
			length = std::snprintf(text, room, "%s-apple-%s", system.machine, kind.c_str());
#endif
			break;
		}
		case computed::ostype:
		case computed::machtype:
		case computed::cputype: {
			utsname system{};
			if (::uname(&system) != 0)
				return false;
			if (what != computed::ostype) {
				length = std::snprintf(text, room, "%s", system.machine);
				break;
			}
#if defined(__linux__)
			length = std::snprintf(text, room, "linux-gnu");
#else
			length = std::snprintf(text, room, "%s%s", system.sysname, system.release);
			for (char* c = text; *c != '\0'; ++c)
				if (*c >= 'A' && *c <= 'Z')
					*c = static_cast<char>(*c - 'A' + 'a');
#endif
			break;
		}
		case computed::vendor:
#if defined(__APPLE__)
			value = "apple";
#else
			value = "unknown";
#endif
			return true;
		case computed::tty:
		case computed::tty_idle: {
			// zsh's: the terminal of stdin, else of stdout, else the process's
			// own; empty without one.
			const char* terminal = ::ttyname(STDIN_FILENO);
			if (terminal == nullptr)
				terminal = ::ttyname(STDOUT_FILENO);
			if (terminal == nullptr) {
				const int fd = ::open("/dev/tty", O_RDONLY | O_NOCTTY | O_CLOEXEC);
				if (fd >= 0) {
					terminal = "/dev/tty";
					(void)::close(fd);
				}
			}
			if (what == computed::tty) {
				length = std::snprintf(text, room, "%s", terminal != nullptr ? terminal : "");
				break;
			}
			struct stat status{};
			length = std::snprintf(text, room, "%lld",
			                       terminal == nullptr || ::stat(terminal, &status) != 0
				                       ? -1LL
				                       : static_cast<long long>(::time(nullptr) - status.st_atime));
			break;
		}
		case computed::host:
			if (::gethostname(text, room - 1) != 0)
				return false;
			length = static_cast<int>(std::strlen(text));
			break;
		case computed::username:
		case computed::logname: {
			// Kept per user id, as zsh keeps it: each question goes to another
			// process and back, 0.3 ms on macOS. And in a string of its own, for
			// a prompt holds the name while it asks for $SECONDS (#354).
			const uid_t id = ::geteuid();
			if (_user_name.empty() || _user_name_of != id) {
				const passwd* const user = ::getpwuid(id);
				if (user == nullptr || user->pw_name == nullptr)
					return false;
				_user_name.assign(user->pw_name);
				_user_name_of = id;
			}
			value = _user_name;
			return true;
		}
		case computed::home: {
			// Only where the environment has none.
			const passwd* const user = ::getpwuid(::geteuid());
			if (user == nullptr || user->pw_dir == nullptr)
				return false;
			length = std::snprintf(text, room, "%s", user->pw_dir);
			break;
		}
		case computed::bash_command:
			if (_command_pin != nullptr) {
				value = _command_pin->view();
				return true;
			}
			_command_text.clear();
			running_command(_command_text);
			value = _command_text.view();
			return true;
		case computed::bash_path: value = _own_path.view(); return true;
		case computed::bash_pid:
			length = std::snprintf(text, room, "%d", static_cast<int>(::getpid()));
			break;
		case computed::bash_argv0: value = script_name_value(); return true;
		case computed::histcmd:
			length = std::snprintf(text, room, "%llu",
			                       static_cast<unsigned long long>(like_zsh() ? zsh_history_number(*this)
			                                                                   : bash_history_number(*this)));
			break;
		case computed::srandom: {
			uint32_t number = 0;
			if (::getentropy(&number, sizeof number) != 0)
				return false;
			length = std::snprintf(text, room, "%u", number);
			break;
		}
		case computed::shell: {
			const passwd* const user = ::getpwuid(::getuid());
			if (user == nullptr || user->pw_shell == nullptr)
				return false;
			length = std::snprintf(text, room, "%s", user->pw_shell);
			break;
		}
		case computed::status: length = std::snprintf(text, room, "%d", last_status()); break;
		case computed::argc:
			length = std::snprintf(text, room, "%zu", positional_count());
			break;
		case computed::oldpwd: return lookup("PWD", value);
		case computed::subshell:
			length = std::snprintf(text, room, "%lld",
			                       static_cast<long long>(_computed.subshells + open_subshells()));
			break;
		case computed::eval_context: {
			const array_view all = zsh_array_view(zsh_array::eval_context);
			_table_value.clear();
			for (uint32_t i = 0; i < all.count; ++i) {
				if (i != 0)
					_table_value.push_back(':');
				_table_value.append(all[i]);
			}
			value = _table_value.view();
			return true;
		}
		case computed::shellopts:
		case computed::bashopts:
			_joined_elements.clear();
			join_bash_options(*this, what == computed::shellopts, _joined_elements);
			value = _joined_elements;
			return true;
		case computed::epochseconds:
			length = std::snprintf(text, room, "%lld",
			                       static_cast<long long>(nanoseconds(CLOCK_REALTIME) / 1'000'000'000));
			break;
		case computed::epochrealtime: {
			const int64_t now = nanoseconds(CLOCK_REALTIME);
			if (of_module) {
				length = std::snprintf(text, room, "%lld.%09lld0", static_cast<long long>(now / 1'000'000'000),
				                       static_cast<long long>(now % 1'000'000'000));
				break;
			}
			const long long us = now / 1000;
			length = std::snprintf(text, room, "%lld.%06lld", us / 1'000'000, us % 1'000'000);
			break;
		}
	}
	if (length < 0)
		return false;
	value = std::string_view{text, std::min(static_cast<size_t>(length), room - 1)};
	return true;
}

// zsh sets $ZSH_VERSION itself: an exported one of a parent keeps the export
// and gets this shell's value.
void shell_state::start_as_zsh(bool interactive) {
	// A script has no prompt: `[[ -z $PS1 ]]` is how some ask (#486).
	if (!interactive)
		for (const std::string_view name : {std::string_view{"PS1"}, std::string_view{"PROMPT"},
		                                    std::string_view{"PS2"}, std::string_view{"PROMPT2"}})
			if (variable* const prompt = _vars.find(name);
			    prompt != nullptr && (prompt->value.view() == "$ " || prompt->value.view() == "> "))
				prompt->value.clear();
	if (variable* const parent = _vars.find("PPID"); parent != nullptr)
		parent->readonly = true;
	for (const auto& [name, value] : {std::pair{std::string_view{"ZSH_VERSION"}, kZshVersion},
	                                  std::pair{std::string_view{"LESH_VERSION"}, std::string_view{LESH_VERSION}}})
		if (const variable* const inherited = _vars.find(name);
		    inherited != nullptr && inherited->value.view() != value)
			_vars.insert_or_assign(name, variable{value, true});
}

// The command of `zpty` is a shell of its own: its `$$` is its pid, and its
// `$PPID` the shell that started it.
void shell_state::become_a_shell() {
	_pid = static_cast<int>(::getpid());
	_vars.insert_or_assign("PPID", variable{tl::decimal{::getppid()}, false, like_zsh()});
}

[[gnu::cold, gnu::noinline]] bool shell_state::refuses_write(std::string_view name) const {
	if (!like_zsh())
		return false;
	if (std::find(std::begin(kReadonlyScalars), std::end(kReadonlyScalars), name) != std::end(kReadonlyScalars)) {
		const auto what = static_cast<unsigned>(computed_named(name, _emulation.shell));
		return (_computed.unset >> what & 1u) == 0;
	}
	const zsh_array which = zsh_array_named(name);
	return which != zsh_array::none && which > zsh_array::dirstack;
}

// `export` and `readonly` of a parameter that is computed but never changes: it
// becomes a variable with that value.
[[gnu::cold]] bool shell_state::hold_constant(std::string_view name) {
	if (zsh_array_named(name) == zsh_array::signals)
		return seed_zsh_array(name) != nullptr;
	if (!kComputedNames.may_have(name) || !like_zsh())
		return false;
	switch (computed_named(name, _emulation.shell)) {
		case computed::zsh_version:
		case computed::lesh_version:
		case computed::ostype:
		case computed::machtype:
		case computed::cputype:
		case computed::vendor:
		case computed::tty:
		case computed::host: break;
		default: return false;
	}
	std::string_view value;
	if (!lookup_computed(name, value))
		return false;
	_vars.try_emplace(name, value, false);
	return true;
}

void shell_state::start_as_bash(bool prompts_on_pipe) {
	_history_from_pipe = prompts_on_pipe;
	_records_history = _interactive && !_runs_command_string;
	// $BASH is a full path, and stays right after a `cd`.
	if (!_own_path.empty() && _own_path[0] != '/')
		if (tl::string own = physical_working_directory(); !own.empty()) {
			own += '/';
			own += _own_path.view().substr(_own_path.view().starts_with("./") ? 2 : 0);
			_own_path = std::move(own);
		}
	for (const bool set_names : {true, false}) {
		const std::string_view name = set_names ? "SHELLOPTS" : "BASHOPTS";
		const variable* const inherited = _vars.find(name);
		if (inherited == nullptr)
			continue;
		const tl::string list{inherited->value.view()};
		_vars.insert_or_assign(name, variable{std::string_view{}, true, false, false});
		_exports_option_lists = true;
		note_write(true);
		take_bash_option_list(*this, set_names, list);
	}
	if (std::string_view traced; lookup("BASH_XTRACEFD", traced))
		note_trace_fd(&traced, false);
	for (const std::string_view name : {"PPID", "UID", "EUID"})
		if (variable* const v = _vars.find(name); v != nullptr) {
			(void)change_attributes(name, attr_integer, 0, 0);
			v->readonly = true;
		}
	for (const char* const name : {"PS1", "PS2"}) {
		const char* const inherited = std::getenv(name);
		if (inherited != nullptr && _interactive)
			(void)set_exported(name, inherited);
		else if (!_interactive && name[2] == '1')
			(void)unset(name);
		else if (prompts_on_pipe && name[2] == '1')
			(void)set(name, "\\s-\\v\\$ ");
	}
}

// $SHELLOPTS and $BASHOPTS, which only bash has and nobody may write (#469).
bool shell_state::is_bash_option_list(std::string_view name) const noexcept {
	return current_emulation().shell == emulation::bash &&
	       (name == "SHELLOPTS" || name == "BASHOPTS");
}

// A write to $RANDOM seeds it, one to $SECONDS says what it is now. False when
// the name is an ordinary variable.
bool shell_state::assign_computed(std::string_view name, std::string_view value) {
	const computed what = computed_named(name, current_emulation().shell);
	if ((_computed.unset >> static_cast<unsigned>(what) & 1u) != 0 || _vars.find(name) != nullptr)
		return false;
	switch (what) {
		case computed::bash_pid:
		case computed::srandom: return true;  // bash takes the write and drops it
		case computed::bash_argv0: set_script_name(value); return true;
		case computed::random:
		case computed::seconds:
		case computed::subshell: break;
		default: return false;
	}
	const tl::small_string text{value};
	const double number = std::strtod(text.c_str(), nullptr);
	if (what == computed::subshell)
		_computed.subshells = static_cast<int64_t>(number) - open_subshells();
	else if (what == computed::random) {
		_computed.random = (static_cast<uint32_t>(static_cast<int64_t>(number)) * 2654435761u) | 1u;
		_computed.random_level = open_subshells();
	} else
		_computed.started = monotonic_nanoseconds() - static_cast<int64_t>(number * 1e9);
	return true;
}

std::string_view shell_state::home_directory() const {
	std::string_view home;
	if (lookup("HOME", home))
		return home;
	return "/";
}

// `~user`. getpwnam is libc, so ADR-0005's one-self-contained-binary rule is not
// at issue: there is no runtime shared-library dependency a static build would not
// already have. A miss is cached as an empty string, so `~nosuchuser` in a loop
// does not hit the password database every iteration.
bool shell_state::home_directory_of(std::string_view user, std::string_view& out) const {
	if (user.empty())
		return false;
	if (const char c = user[0]; (c == '+' || c == '-' || (c >= '0' && c <= '9')) &&
	                            _emulation.shell != emulation::sh) [[unlikely]]
		if (const std::string_view digits = user.substr(c == '+' || c == '-');
		    digits.find_first_not_of("0123456789") == std::string_view::npos)
			return stacked_directory(c, digits, out);
	// zsh looks at its named directories and the parameters first (#444).
	const bool zsh = has_zsh_tables_preset();
	if (zsh && named_directory_of(user, out))
		return true;
	const auto remember = [&] {
		if (zsh && _interactive)
			remember_directory(user, out, directory_source::user);
		return true;
	};
	if (const tl::string* const cached = _user_homes.find(user)) {
		if (cached->empty())
			return false;
		out = *cached;
		return remember();
	}
	// getpwnam wants a NUL-terminated name, and a string_view is not one.
	const tl::nul_terminated name{user};
	const struct passwd* entry = ::getpwnam(name.c_str());
	const tl::string& home = *_user_homes.try_emplace(
		user, std::string_view{entry != nullptr && entry->pw_dir != nullptr ? entry->pw_dir : ""}).first;
	if (home.empty())
		return false;
	out = home;
	return remember();
}

// zsh's and bash's `~+` and `~-`, $PWD and $OLDPWD, and `~2`, `~+2` and `~-2`, a
// directory of the stack counted from its top or, for the last, from its end.
bool shell_state::stacked_directory(char sign, std::string_view digits,
                                    std::string_view& out) const {
	// zsh's is the directory itself, whatever was assigned to $PWD.
	const auto here = [&] {
		out = working_directory();
		return (like_zsh() && !out.empty()) || lookup("PWD", out);
	};
	if (digits.empty())
		return (sign == '-' && lookup("OLDPWD", out)) || ((sign == '+' || like_zsh()) && here());
	const auto& stack = directory_stack();
	const numeric_result n = parse_integer(digits, numeric_site::dir_stack_index);
	const size_t count = stack.size() + 1;  // the working directory is the first
	if (n.status != numeric_parse::ok || static_cast<uint64_t>(n.value) >= count)
		return false;
	auto at = static_cast<size_t>(n.value);
	if (sign == (_options.on(zsh_opt::opt::pushdminus) ? '+' : '-'))
		at = count - 1 - at;
	if (at == 0)
		return here();
	out = stack[at - 1].view();
	return true;
}

std::string_view shell_state::ifs() const {
	// THE ENTRY IS CACHED, NOT THE VALUE (#327). _vars's slots never move (#350),
	// so the address of IFS's entry holds across every insert and rehash and changes
	// only when the entry is erased - and every erase clears the cache. Reading
	// the value through it on each call means an assignment, `local IFS`, scope
	// exit and an `IFS=x cmd` prefix and its restore need no invalidation of
	// their own: each writes this entry in place. An absent IFS is not cached,
	// so the insert that brings it back cannot be missed.
	if (_ifs_entry == nullptr) {
		const auto it = _vars.find("IFS");
		if (it == nullptr)
			return ifs_default();
		_ifs_entry = it;
	}
	// POSIX: when IFS is unset, splitting behaves as if it were space-tab-newline.
	// When it is set but empty, no splitting happens at all - which is why this
	// returns the value rather than falling back on emptiness. lookup's rules: a
	// readonly-only entry is unset and an Array is not a scalar.
	if (_ifs_entry->assigned && _ifs_entry->array_slot == 0)
		return _ifs_entry->value;
	return ifs_default();
}

std::string_view shell_state::ifs_default() const noexcept {
	return _special_ties ? kZshIfsDefault : kIfsDefault;
}

void shell_state::set_nul_positional(char* const* argv) {
	_positional.replace(argv_count(argv), [this, argv](size_t i) { return argument(argv[i]); });
}

void shell_state::note_nul_word(std::string_view word) {
	if (_nul_words.empty())
		_declaration_operands.push_back(declaration_operand{});
	_nul_words.push_back(word);
}

void shell_state::drop_operands(std::span<char* const> argv) noexcept {
	tl::erase_if(_nul_words, [&](std::string_view word) {
		return std::find(argv.begin(), argv.end(), word.data()) != argv.end();
	});
	tl::erase_if(_declaration_operands, [&](const declaration_operand& op) {
		return op.text == nullptr ? _nul_words.empty()
		                          : op.index < argv.size() && argv[op.index] == op.text;
	});
}

std::string_view shell_state::nul_argument(const char* word) const noexcept {
	for (const std::string_view known : _nul_words)
		if (known.data() == word)
			return known;
	return std::string_view{word};
}

namespace {

// The TEXT half of names_current_directory: absolute, and no `.` or `..`
// component. Separate because the removed-directory fallback below needs it
// alone - there is nothing left to stat.
bool is_canonical_absolute(std::string_view path) {
	// Absolute first, because everything after it is meaningless otherwise: `PWD=foo`
	// is a plain assignment any script may make, and a relative value stat'ed below
	// would be resolved against the very directory the question is about.
	if (path.empty() || path.front() != '/')
		return false;

	// No component that is dot or dot-dot. POSIX 2.5.3 describes PWD as an absolute
	// pathname containing neither, and a shell that adopts `/tmp/.` then prints it
	// from `pwd` is naming a directory whose real name it knows. This is a deliberate
	// divergence - dash, bash and ksh keep such a value, zsh replaces it as this does
	// - and it is the one rule here that a stat cannot express: `/tmp/.` and `/tmp`
	// share a device and an inode, so only the text can tell them apart.
	//
	// Dot-dot is the half that can mislead rather than merely look wrong. `cd -L`
	// canonicalizes `..` LEXICALLY against $PWD, so a dot-dot the shell did not put
	// there itself is a claim about the shape of the tree that nothing has checked.
	for (size_t at = 0; at <= path.size();) {
		const size_t slash = path.find('/', at);
		const std::string_view part = path.substr(
			at, slash == std::string_view::npos ? std::string_view::npos : slash - at);
		if (part == "." || part == "..")
			return false;
		if (slash == std::string_view::npos)
			break;
		at = slash + 1;
	}
	return true;
}

} // namespace

bool shell_state::names_current_directory(std::string_view path) {
	if (!is_canonical_absolute(path))
		return false;

	// And it must NAME this directory. Device and inode rather than text: a logical
	// pathname legitimately differs from getcwd's physical answer wherever a symlink
	// is involved, which is the whole content of the -L/-P distinction #46 built.
	// `/tmp` and `/private/tmp` are one directory and these two numbers say so.
	struct stat named{};
	struct stat here{};
	const tl::nul_terminated terminated{path};   // stat needs a NUL, string_view has none
	if (::stat(terminated.c_str(), &named) != 0 || ::stat(".", &here) != 0)
		return false;
	return named.st_dev == here.st_dev && named.st_ino == here.st_ino;
}

tl::string shell_state::physical_working_directory() {
	// PATH_MAX on the stack rather than getcwd's allocating GNU extension, which is
	// not portable, and rather than a growing loop, which would answer a question
	// nothing here asks: a pathname the kernel cannot fit in PATH_MAX is one no
	// operand could name either.
	char buffer[PATH_MAX];
	if (::getcwd(buffer, sizeof buffer) == nullptr)
		return {};
	return tl::string{std::string_view{buffer}};
}

tl::string shell_state::logical_working_directory() const {
	return _working_directory.empty() ? physical_working_directory()
	                                  : tl::string{_working_directory.view()};
}

void shell_state::find_working_directory() {
	std::string_view inherited;
	const bool has_pwd = lookup("PWD", inherited);
	if (has_pwd && names_current_directory(inherited)) {
		_working_directory.assign(inherited);
		return;
	}
	if (const tl::string here = physical_working_directory(); !here.empty()) {
		_working_directory.assign(here.view());
		_vars.insert_or_assign("PWD", variable{here, true});
	} else if (has_pwd && is_canonical_absolute(inherited)) {
		// Started in a directory that is gone: the last name anybody had, so that
		// `cd ..` is its parent and never `/` (#273 B-9).
		_working_directory.assign(inherited);
	}
}

namespace {
// Whether parse_integer's C bases read `text` as octal: blanks, a sign, then a
// `0` and an octal digit.
bool reads_as_octal(std::string_view text) noexcept {
	size_t at = 0;
	while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n'))
		++at;
	if (at < text.size() && (text[at] == '-' || text[at] == '+'))
		++at;
	return at + 1 < text.size() && text[at] == '0' && text[at + 1] >= '0' && text[at + 1] <= '7';
}

// `08` and its like: a leading 0 with a digit no octal number has.
bool bad_octal(std::string_view text) noexcept {
	size_t i = text.find_first_not_of(" \t\n");
	if (i == std::string_view::npos)
		return false;
	if (text[i] == '-' || text[i] == '+')
		++i;
	return i + 1 < text.size() && text[i] == '0' && text[i + 1] >= '0' && text[i + 1] <= '9' &&
	       text.find_first_of("89", i) != std::string_view::npos;
}
} // namespace

arith_value shell_state::read_value(std::string_view name, bool& is_set,
                                    std::string_view& expression) const {
	std::string_view text;
	is_set = lookup(name, text);
	if (!is_set)
		return read_array_value(name, is_set, expression);
	arith_value value = number_of(text, expression);
	if (_numbers != 0 && (!expression.empty() || (_numbers & numbers_cut) != 0)) [[unlikely]]
		read_kept_number(name, value, expression);
	return value;
}

[[gnu::noinline]] void shell_state::read_kept_number(std::string_view name, arith_value& value,
                                                     std::string_view& expression) const {
	if (!_options.on(zsh_opt::opt::zsharithmetic) && (_numbers & numbers_based) == 0)
		return;
	name = read_name(name);
	const variable* const v = _vars.find(name);
	if (v == nullptr) {
		// `typeset -F SECONDS`: the live one, not its decimals.
		if (name == "SECONDS" && _computed.seconds_digits >= 0) {
			value = arith_value::real(static_cast<double>(monotonic_nanoseconds() - _computed.started) / 1e9);
			expression = {};
		}
		return;
	}
	if ((v->attrs & attr_integer) == 0 || !v->assigned || v->array_slot != 0)
		return;
	const attribute_extra* const extra = _attribute_extras.find(name);
	if (extra == nullptr)
		return;
	expression = {};
	value = extra->holds_real ? arith_value::real(extra->real()) : number_of(extra->raw, expression);
}

// read_value for a name that is no scalar: an Array, or unset.
arith_value shell_state::read_array_value(std::string_view name, bool& is_set,
                                          std::string_view& expression) const {
	std::string_view text;
	is_set = false;
	{
		// Under ksharrays an Array reads as its first element here too (#345),
		// an associative one as its first value, in bash its key 0. In zsh's reading it is its elements,
		// joined: a number when there is one of them.
		parameter_value v;
		if (!lookup_value(name, v) || !v.is_array)
			return {};  // unset is zero, not an error
		is_set = true;
		if (_options.on(zsh_opt::opt::ksharrays)) {
			if (v.is_hash() && _options.on(zsh_opt::opt::zshdiagnostics)) {
				text = v.elements.count != 0 ? v.elements[0] : std::string_view{};
			} else if (v.is_hash()) {
				if (!lookup_key(name, "0", text))
					return {};
			} else if (v.elements.count == 0 ||
			           (v.shape == array_shape::gapped && !has_element(name, 0))) {
				is_set = false;
				return {};
			} else {
				text = v.elements[0];
			}
		} else {
			_joined_elements.clear();
			for (uint32_t i = 0; i < v.elements.count; ++i) {
				if (i != 0)
					_joined_elements.push_back(' ');
				_joined_elements.append(v.elements[i]);
			}
			text = _joined_elements;
			if (text.empty())
				return {};
		}
	}
	return number_of(text, expression);
}

// A variable's text as arithmetic reads it: the integer, or - when it is not one -
// the text in `expression` and 0, for the evaluator to read the way its mode says.
arith_value shell_state::number_of(std::string_view text, std::string_view& expression) const {
	// THE SECOND PLACE A LITERAL IS BUILT, and it had the same undefined behaviour
	// arithmetic.cpp's parse_number did (#59): `value * 10 + digit` in an int64_t
	// overflows on any value past INT64_MAX, and `-value` overflows again at the
	// negative limit. It could not even represent INT64_MIN, whose magnitude 2^63
	// does not fit the signed accumulator it was being built in - so
	// `m=$((-9223372036854775807 - 1)); echo $((m))` could not round-trip.
	//
	// BOTH ANSWERS THIS SITE NEEDS COME BACK IN ONE FIELD (#63), and both are
	// deliberate rather than convenient:
	//
	//   - A NON-NUMBER IS ZERO. POSIX leaves it unspecified, and lesh answers 0
	//     rather than the `Illegal number` dash raises - which is what makes
	//     `i=$((i+1))` work without initialising i first. This is the one policy
	//     in the table that would be a defect at any other site, and it is why the
	//     shared parser reports WHICH WAY it failed instead of choosing for its
	//     callers.
	//   - A NUMBER TOO LARGE TO REPRESENT IS CLAMPED, which is what parse_number
	//     does with an over-large literal, so "too large" means one thing whether
	//     the digits were written in the expression or read out of a variable.
	//
	// numeric_result::value is zero for the first and the clamped bound for the
	// second, so neither needs a branch here.
	const numeric_result r = parse_integer(text, numeric_site::variable_as_number);
	if (r.status != numeric_parse::ok) [[unlikely]] {
		// bash's reading wraps, and the evaluator has it.
		if (r.status == numeric_parse::not_a_number || _options.on(zsh_opt::opt::basharrays)) {
			expression = text;
			return {};
		}
	}
	// Without octalzeroes a value's leading 0 is decimal too, as a literal's is
	// (#339): x=010 is ten. Only a value that read as octal is read again.
	// The first byte decides most values: a digit 1-9 is never octal.
	// bash refuses a leading 0 with an 8 or a 9 after it, which the evaluator says.
	if (!text.empty() && !(text[0] >= '1' && text[0] <= '9') && _options.on(zsh_opt::opt::basharrays) &&
	    bad_octal(text)) [[unlikely]] {
		expression = text;
		return {};
	}
	if (!text.empty() && !(text[0] >= '1' && text[0] <= '9') && r.status == numeric_parse::ok &&
	    !_options.on(zsh_opt::opt::octalzeroes) && reads_as_octal(text)) [[unlikely]]
		return arith_value{parse_integer(text, numeric_site::test_operand).value};
	return arith_value{r.value};
}

bool shell_state::set(std::string_view name, int64_t value) {
	// Arithmetic's port, so the diagnostic is the unprefixed one: dash reports
	// `x: is read only` for `$((x=1))` exactly as it does for `x=1`.
	// to_chars into the stack: an int64_t is at most 20 characters with its sign.
	char digits[24];
	const auto [end, ec] = std::to_chars(digits, digits + sizeof digits, value);
	(void)ec;  // cannot fail: the buffer holds every int64_t
	if (!set(name, std::string_view{digits, static_cast<size_t>(end - digits)})) {
		report_readonly({}, name);
		return false;
	}
	return true;
}

namespace {
// A value as arithmetic stores it: an integer's digits, or a float as `$(( ))`
// prints one (`3.5`, `3.`).
std::string_view shown_value(const arith_value& value, char* text, size_t size) noexcept {
	if (!value.is_float) [[likely]] {
		const auto end = std::to_chars(text, text + size, value.i).ptr;
		return {text, static_cast<size_t>(end - text)};
	}
	return {text, format_float(value.d, 0, 0, text, size)};
}

// The same in `[#base]`'s form.
[[gnu::cold]] std::string_view shaped_value(const arith_value& value, arithmetic_format form, char* text,
                                            size_t size) noexcept {
	form.is_float = value.is_float;
	form.real = value.is_float ? value.d : 0;
	return {text, format_arithmetic(value.is_float ? value.as_integer() : value.i, form, text, size)};
}
} // namespace

// THE WRITE ARITHMETIC MAKES. A plain scalar - nearly every `i++` - is
// one lookup and an assignment into its storage, which is set_variable's own
// path for a name with no hook, no attribute and no array; everything else goes
// through set() and then reads back what was stored.
bool shell_state::set_value(std::string_view name, arith_value& value) {
	if ((_numbers & numbers_apart) != 0 && store_float(name, value)) [[unlikely]]
		return true;
	char text[kArithmeticTextMax];
	const std::string_view shown = shown_value(value, text, sizeof text);
	const auto it = _vars.find(name);
	if (it != nullptr && it->assigned && it->array_slot == 0 && !it->readonly &&
	    (it->attrs & (kSlowWriteAttributes & ~attr_integer)) == 0 && !has_write_hook(name)) [[likely]] {
		if ((it->attrs & attr_integer) != 0)
			return store_integer(*it, name, value, shown);
		const bool unchanged = in_environment(*it) && it->value == shown;
		it->value = shown;
		it->exported = it->exported || _options.all_export;
		note_write(it->exported && !unchanged);
		return true;
	}
	return set_value_slowly(name, value, shown);
}

// `$MBEGIN`, written by every match: the integer it already is takes the digits
// without evaluating them.
void shell_state::assign_integer(std::string_view name, int64_t value) {
	if (const auto it = _vars.find(name);
	    it != nullptr && it->assigned && it->attrs == attr_integer && !it->readonly &&
	    it->array_slot == 0 && !it->exported && _vars.layers() == 0) [[likely]] {
		const auto extra = _attribute_extras.find(name);
		if (extra != nullptr && extra->width == 0 && extra->numeric_kind == 0 &&
		    extra->base == 0) [[likely]] {
			const tl::decimal digits{value};
			extra->keep(std::string_view{digits});
			it->value = std::string_view{digits};
			note_write(false);
			return;
		}
	}
	arith_value number{value};
	(void)set_value(name, number);
}

// The integer pass's read: read_value's lookup, and `plain` false for
// a value that is not an integer - a float's text never parses as one.
int64_t shell_state::read_integer(std::string_view name, bool& is_set, bool& plain) const {
	std::string_view text;
	is_set = lookup(name, text);
	if (!is_set) [[unlikely]] {
		std::string_view expression;
		const arith_value v = read_array_value(name, is_set, expression);
		plain = !v.is_float && expression.empty();
		return v.is_float ? 0 : v.i;
	}
	// number_of's reading, inline: nearly every value is a plain integer.
	const numeric_result r = parse_integer(text, numeric_site::variable_as_number);
	if (r.status != numeric_parse::ok) [[unlikely]] {
		if (r.status == numeric_parse::not_a_number || _options.on(zsh_opt::opt::basharrays)) {
			if ((_numbers & numbers_based) != 0)
				return kept_integer(name, plain);
			plain = false;
			return 0;
		}
	}
	if (!text.empty() && !(text[0] >= '1' && text[0] <= '9')) [[unlikely]] {
		if (_options.on(zsh_opt::opt::basharrays) && bad_octal(text)) {
			plain = false;
			return 0;
		}
		if (r.status == numeric_parse::ok && !_options.on(zsh_opt::opt::octalzeroes) &&
		    reads_as_octal(text))
			return parse_integer(text, numeric_site::test_operand).value;
	}
	return r.value;
}

// The integer pass's write: set_value's plain-scalar path, with the old
// text kept so the write can be undone. Anything else is left for the wide
// pass, unwritten.
integer_write shell_state::write_integer(std::string_view name, int64_t value, arith_undo& undo) {
	const auto it = _vars.find(name);
	if (it == nullptr || !it->assigned || it->array_slot != 0 || it->readonly ||
	    (it->attrs & kSlowWriteAttributes) != 0) [[unlikely]]
		return integer_write::slow;
	const std::string_view old = it->value;
	if (old.size() > sizeof undo.text || has_write_hook(name)) [[unlikely]]
		return integer_write::slow;
	undo.name = name.data();
	undo.name_length = static_cast<uint32_t>(name.size());
	undo.length = static_cast<uint8_t>(old.size());
	// A counter's digits are short: two overlapping fixed-size copies, not a
	// call into memmove for a few bytes.
	const size_t n = old.size();
	if (n >= 8 && n <= 16) {
		std::memcpy(undo.text, old.data(), 8);
		std::memcpy(undo.text + n - 8, old.data() + n - 8, 8);
	} else if (n >= 4 && n < 8) {
		std::memcpy(undo.text, old.data(), 4);
		std::memcpy(undo.text + n - 4, old.data() + n - 4, 4);
	} else if (n > 0 && n < 4) {
		undo.text[0] = old[0];
		undo.text[n / 2] = old[n / 2];
		undo.text[n - 1] = old[n - 1];
	} else if (n > 16) {
		std::memcpy(undo.text, old.data(), n);
	}
	char digits[24];
	const auto end = std::to_chars(digits, digits + sizeof digits, value).ptr;
	const std::string_view shown{digits, static_cast<size_t>(end - digits)};
	const bool unchanged = in_environment(*it) && old == shown;
	it->value = shown;
	it->exported = it->exported || _options.all_export;
	note_write(it->exported && !unchanged);
	return integer_write::ok;
}

void shell_state::restore_integer(const arith_undo& undo) {
	const auto it = _vars.find(undo.name_view());
	if (it == nullptr)
		return;
	it->value = std::string_view{undo.text, undo.length};
	note_write(it->exported);
}

namespace {
// The scalars zsh itself keeps, as `${(t)}` names them.
constexpr std::string_view kShownIntegers[] = {"UID", "EUID", "GID", "EGID", "SHLVL", "FUNCNEST", "HISTSIZE",
                                               "SAVEHIST"};
constexpr std::string_view kShownReadonlyIntegers[] = {"status", "LINENO", "ARGC", "PPID", "TTYIDLE", "HISTCMD",
                                                       "ZSH_SUBSHELL"};
constexpr std::string_view kShownScalars[] = {"USERNAME", "TERM", "WORDCHARS", "NULLCMD", "READNULLCMD",
                                              "histchars", "HISTCHARS", "PROMPT", "prompt"};
template <size_t N>
bool one_of(const std::string_view (&names)[N], std::string_view name) noexcept {
	return std::find(std::begin(names), std::end(names), name) != std::end(names);
}
} // namespace

bool shell_state::set_value_slowly(std::string_view name, arith_value& value,
                                   std::string_view shown) {
	// zsh makes a name arithmetic CREATES numeric: `(( n = 3 ))` leaves an
	// integer and `(( n = 3.5 ))` a `typeset -F`, so `${(t)n}` says so - unless
	// posixidentifiers, where it is a scalar as in POSIX.
	const auto it = _vars.find(name);
	const bool fresh = it == nullptr || !it->assigned || it->array_slot != 0;
	// `export n` made a scalar in zsh.
	const bool typed = fresh && (it == nullptr || it->assigned || !it->exported) && (it == nullptr || !it->readonly) &&
	                   _options.on(zsh_opt::opt::zsharithmetic) &&
	                   !_options.on(zsh_opt::opt::posixidentifiers);
	bool stored = false;
	const int8_t base = literal_base;
	if (typed) {
		const creation_hold numeric{*this, _creates == creation::quiet ? creation::quiet
		                                                               : creation::numeric};
		stored = set(name, shown);
	} else {
		stored = set(name, shown);
	}
	if (!stored) {
		report_readonly({}, name);
		return false;
	}
	if (typed) {
		const bool ten = has_write_hook(name) && one_of(kShownIntegers, name);
		set_numeric_format(name, value.is_float ? 'f' : 0, 0, ten && !value.is_float ? 10 : 0);
		(void)change_attributes(name, attr_integer, 0, 0);
	}
	literal_base = base;
	// As a constant its digits are one too large.
	if (typed && !value.is_float && value.i == INT64_MIN) [[unlikely]]
		return set_value(name, value);
	// What was stored is what the assignment answers: an integer variable
	// keeps the integer part, a float one a float.
	const auto now = _vars.find(name);
	if (now != nullptr && (now->attrs & attr_integer) != 0) {
		const char kind = numeric_kind(name);
		if (kind == 0 && value.is_float)
			value = arith_value{value.as_integer()};
		else if (kind != 0 && !value.is_float)
			value = arith_value::real(static_cast<double>(value.i));
	}
	return true;
}

arith_value shell_state::read_element(std::string_view name, int64_t index, bool& is_set,
                                      std::string_view& expression) const {
	parameter_value v;
	is_set = lookup_value(name, v);
	if (!is_set)
		return {};
	const int64_t i = zsh_opt::subscript_index(index, _options.on(zsh_opt::opt::ksharrays));
	const int64_t count = v.elements.count;
	if (v.is_array && v.shape == array_shape::dense && i >= 1 && i <= count) [[likely]]
		return number_of(v.elements[static_cast<uint32_t>(i - 1)], expression);
	return read_other_element(name, v, i, expression);
}

// Everything but a set element of a dense Array: a scalar, a subscript from the
// end or past it, an Array with gaps (#349).
[[gnu::noinline]] arith_value shell_state::read_other_element(std::string_view name,
                                                              const parameter_value& v, int64_t i,
                                                              std::string_view& expression) const {
	const int64_t count = v.elements.count;
	if (!v.is_array) {
		if (_options.on(zsh_opt::opt::ksharrays)) {
			if (i == 1)
				return number_of(v.scalar, expression);
			if (i < 0 && _options.on(zsh_opt::opt::basharrays))
				report("%.*s: bad array subscript", static_cast<int>(name.size()), name.data());
			return {};
		}
		// A scalar's character, as in `$s[2]`.
		const auto size = static_cast<int64_t>(v.scalar.size());
		const int64_t at = i < 0 ? size + 1 + i : i;
		return at < 1 || at > size ? arith_value{}
		                           : number_of(v.scalar.substr(static_cast<size_t>(at - 1), 1), expression);
	}
	int64_t at = i < 0 ? count + 1 + i : i;
	if (v.shape == array_shape::gapped) [[unlikely]] {
		const array_indices gapped = lookup_indices(name);
		const int64_t index = zsh_opt::index_named(i, gapped.end());
		at = index < 0 ? 0 : gapped.has(index) ? int64_t{gapped.position(index)} + 1 : count + 1;
	}
	if (at < 1 || at > count) {
		if (at < 1 && _options.on(zsh_opt::opt::basharrays)) [[unlikely]]
			report("%.*s: bad array subscript", static_cast<int>(name.size()), name.data());
		return {};
	}
	return number_of(v.elements[static_cast<uint32_t>(at - 1)], expression);
}

arith_value shell_state::read_keyed(std::string_view name, std::string_view key,
                                    std::string_view& expression) const {
	std::string_view text;
	return lookup_key(name, key, text) ? number_of(text, expression) : arith_value{};
}

element_write shell_state::set_keyed(std::string_view name, std::string_view key,
                                     arith_value& value) {
	if (is_readonly(name)) {
		report_readonly({}, name);
		return element_write::refused;
	}
	char text[kArithmeticTextMax];
	const std::string_view shown = output_form != nullptr ? shaped_value(value, *output_form, text, sizeof text)
	                                                      : shown_value(value, text, sizeof text);
	return set_key(name, key, shown, false)
	           ? element_write::ok
	           : element_write::bad_subscript;
}

element_write shell_state::set_element_value(std::string_view name, int64_t index,
                                             arith_value& value) {
	const int64_t i = zsh_opt::subscript_index(index, _options.on(zsh_opt::opt::ksharrays));
	if (i == 0)
		return element_write::bad_subscript;
	char text[kArithmeticTextMax];
	const std::string_view shown = output_form != nullptr ? shaped_value(value, *output_form, text, sizeof text)
	                                                      : shown_value(value, text, sizeof text);
	if (set_element(name, i, shown)) [[likely]]
		return element_write::ok;
	if (!is_readonly(name))
		return element_write::bad_subscript;
	report_readonly({}, name);
	return element_write::refused;
}

bool shell_state::store_float(std::string_view name, arith_value& value) {
	variable* const v = _vars.find(name);
	if (v == nullptr || (v->attrs & attr_integer) == 0 || !v->assigned || v->array_slot != 0 ||
	    v->readonly || has_write_hook(name) || _vars.references())
		return false;
	attribute_extra* const extra = _attribute_extras.find(name);
	if (extra == nullptr || !extra->holds_real || extra->numeric_kind == 0)
		return false;
	t_refusal = nullptr;
	const double real = value.as_double();
	extra->keep(real);
	show_float(*v, *extra);
	value = arith_value::real(real);
	return true;
}

int64_t shell_state::kept_integer(std::string_view name, bool& plain) const noexcept {
	plain = false;
	name = read_name(name);
	const variable* const v = _vars.find(name);
	if (v == nullptr || (v->attrs & attr_integer) == 0 || !v->assigned || v->array_slot != 0)
		return 0;
	const attribute_extra* const extra = _attribute_extras.find(name);
	if (extra == nullptr || extra->holds_real)
		return 0;
	const numeric_result r = parse_integer(extra->raw.view(), numeric_site::test_operand);
	plain = r.status == numeric_parse::ok;
	return plain ? r.value : 0;
}

// An integer variable takes the number itself: its digits need no evaluation.
bool shell_state::store_integer(variable& v, std::string_view name, arith_value& value,
                                std::string_view shown) {
	attribute_extra* const extra = _attribute_extras.find(name);
	if (extra == nullptr || extra->numeric_kind != 0 || value.is_float)
		return set_value_slowly(name, value, shown);
	t_refusal = nullptr;
	extra->keep(shown);
	show_integer(v, *extra);
	return true;
}

bool shell_state::set_shaped(std::string_view name, arith_value& value) {
	const variable* const v = _vars.find(name);
	if (v == nullptr || !v->assigned || v->array_slot != 0) {
		// One the write makes is numeric, or a scalar.
		if (!_options.on(zsh_opt::opt::posixidentifiers) && (v == nullptr || v->assigned || !v->exported))
			return set_value(name, value);
	} else if ((v->attrs & attr_integer) != 0 || has_write_hook(name)) {
		return set_value(name, value);
	}
	char text[kArithmeticTextMax];
	return set_value_slowly(name, value, shaped_value(value, *output_form, text, sizeof text));
}

void shell_state::keep_base(std::string_view name, int8_t literal, int8_t output) {
	name = read_name(name);
	variable* const v = _vars.find(name);
	if (v == nullptr || (v->attrs & attr_integer) == 0 || !v->assigned || v->array_slot != 0)
		return;
	attribute_extra* const extra = _attribute_extras.find(name);
	if (extra == nullptr || extra->numeric_kind != 0 || extra->base != 0)
		return;
	extra->base = output != 0 ? output : literal;
	show(*v, *extra, extra->raw.view());
}

void shell_state::note_based(const attribute_extra& extra) noexcept {
	_bases_shown_for = base_options();
	_numbers |= numbers_based;
	// `FF`, `010` and what a width cut read as other numbers.
	if ((extra.base < 0 || extra.width != 0 || (extra.base == 8 && _bases_shown_for == 3)) &&
	    (_numbers & numbers_cut) == 0) {
		_numbers |= numbers_cut;
		refresh_recorded_mode();
	}
}

[[gnu::cold, gnu::noinline]] void shell_state::show_bases_again() {
	if (base_options() == _bases_shown_for)
		return;
	_bases_shown_for = base_options();
	_attribute_extras.for_each([&](std::string_view name, attribute_extra& extra) {
		if (extra.numeric_kind != 0 || (extra.base != 8 && extra.base != 16))
			return;
		variable* const v = _vars.raw().find(name);
		if (v != nullptr && (v->attrs & attr_integer) != 0 && v->assigned && v->array_slot == 0)
			show(*v, extra, extra.raw.view());
	});
}

void shell_state::set_numeric_format(std::string_view name, char kind, uint8_t precision,
                                     int8_t base) {
	name = read_name(name);
	_vars.touch(name);
	attribute_extra& extra = _attribute_extras[name];
	// zsh: an integer made a float is a new variable, with no form of its own yet.
	if ((extra.numeric_kind != 0) != (kind != 0))
		extra.precision = extra.base = 0;
	extra.numeric_kind = kind;
	// zsh: `float -F f` after `float -E3 f` keeps the precision 3.
	if (precision != 0)
		extra.precision = precision;
	if (base != 0)
		extra.base = base;
}

int8_t shell_state::numeric_base(std::string_view name) const noexcept {
	name = read_name(name);
	const auto v = _vars.find(name);
	if (v == nullptr || (v->attrs & attr_integer) == 0)
		return 0;
	const auto it = _attribute_extras.find(name);
	return it == nullptr || it->numeric_kind != 0 ? int8_t{0} : it->base;
}

char shell_state::numeric_kind(std::string_view name) const noexcept {
	name = read_name(name);
	const auto v = _vars.find(name);
	if (v == nullptr || (v->attrs & attr_integer) == 0)
		return 0;
	const auto it = _attribute_extras.find(name);
	return it == nullptr ? 0 : it->numeric_kind;
}

uint8_t shell_state::numeric_precision(std::string_view name) const noexcept {
	name = read_name(name);
	const auto it = _attribute_extras.find(name);
	return it == nullptr ? 0 : it->precision;
}

bool shell_state::assign_parameter(std::string_view name, std::string_view value) {
	if (name[0] >= '0' && name[0] <= '9') [[unlikely]]
		return assign_positional(name, value, false);
	// `${x=default}`. Reported here rather than in the expander, because the
	// expander must not know what a variable table is - and dash words this one
	// like a plain assignment too.
	if (!set(name, value)) {
		report_readonly({}, name);
		return false;
	}
	return true;
}

bool shell_state::assign_array(std::string_view name,
                               std::span<const std::string_view> elements) {
	// `${(A)name=word}`: worded as an array assignment's refusals are.
	return set_array(name, elements);
}

bool shell_state::assign_key(std::string_view name, std::string_view key,
                             std::string_view value) {
	if (!set_key(name, key, value, false)) {
		report_readonly({}, name);
		return false;
	}
	return true;
}

bool shell_state::assign_element(std::string_view name, int64_t first, int64_t last,
                                 std::string_view value) {
	const std::string_view one[] = {value};
	if (!splice(name, first, last, one)) {
		report_readonly({}, name);
		return false;
	}
	return true;
}

namespace {
} // namespace

bool shell_state::special_parameter(std::string_view name) const {
	std::string_view scalar;
	std::string_view array;
	return write_hooks::special_tie(name, scalar, array) || name == "IFS" || name == "HOME" ||
	       name == "OPTIND" || name == "LINENO" || name == "RANDOM" || name == "SECONDS" ||
	       name == "COLUMNS" || name == "LINES" || name == "PS1" || name == "OPTARG" || (zsh_array_named(name) != zsh_array::none && name != "signals") ||
	       computed_hash(name) || name == "ZSH_EVAL_CONTEXT" || name == "pipestatus" ||
	       one_of(kShownIntegers, name) || one_of(kShownReadonlyIntegers, name) || one_of(kShownScalars, name);
}

// `${(t)name}` (zsh's paramsubst order): the type, then `local`, the
// justification and case attributes, `readonly`, `tied`, `export`, `unique`
// and `special`.
size_t shell_state::describe_parameter(std::string_view name, char* out,
                                       size_t capacity) const {
	parameter_value v;
	if (!name.empty() && static_cast<unsigned char>(name[0]) < 'A' && name[0] != '.') [[unlikely]] {
		// The parameters whose name is a sign or a number.
		const std::string_view type = name == "@" || name == "*" ? "array-readonly-special"
		                              : name == "0"              ? "scalar-special"
		                              : name == "-"              ? "scalar-readonly-special"
		                              : name[0] >= '0' && name[0] <= '9' ? "array-special"
		                                                                 : "integer-readonly-special";
		const size_t length = std::min(type.size(), capacity);
		std::memcpy(out, type.data(), length);
		return length;
	}
	if (!peek_value(name, v)) {
		// Declared without a value under typesettounset, it has a type.
		static constexpr auto unset_row = static_cast<size_t>(zsh_opt::row("typesettounset"));
		const auto it = _vars.find(name);
		if (it == nullptr || it->assigned || !zsh_option_on(unset_row))
			return 0;
		v.is_array = is_array(name) || find_hash(name);
	}
	size_t n = 0;
	const auto put = [&](std::string_view word) {
		if (n != 0 && n < capacity)
			out[n++] = '-';
		for (const char c : word)
			if (n < capacity)
				out[n++] = c;
	};
	if (const zsh_array which = zsh_array_named(name);
	    which != zsh_array::none && which > zsh_array::dirstack) {
		put("array-readonly-hide-hideval-special");
		return n;
	}
	if (name == "dirstack" && zsh_array_named(name) == zsh_array::dirstack) {
		put("array-hide-hideval-special");
		return n;
	}
	const uint8_t attrs = attributes(name);
	std::string_view scalar;
	std::string_view array;
	const bool special_pair = write_hooks::special_tie(name, scalar, array);
	const bool shown_readonly = one_of(kShownReadonlyIntegers, name) && !is_local(name);
	const bool shown_context = name == "ZSH_EVAL_CONTEXT" && !is_local(name);
	const bool integer = (attrs & attr_integer) != 0 || name == "OPTIND" || shown_readonly ||
	                     (one_of(kShownIntegers, name) && !is_local(name)) || name == "RANDOM" || name == "SECONDS" || name == "COLUMNS" || name == "LINES";
	put(v.is_hash() || (v.is_array && find_hash(name)) ? "association" : v.is_array ? "array" : !integer ? "scalar" : numeric_kind(name) != 0 ? "float" : "integer");
	if (is_local(name))
		put("local");
	if ((attrs & attr_left) != 0)
		put("left");
	if ((attrs & attr_right) != 0)
		put("right_blanks");
	if ((attrs & attr_zero) != 0)
		put("right_zeros");
	if ((attrs & attr_lower) != 0)
		put("lower");
	if ((attrs & attr_upper) != 0)
		put("upper");
	if (is_readonly(name) || shown_readonly || shown_context)
		put("readonly");
	if (special_pair || shown_context || (attrs & attr_tied) != 0)
		put("tied");
	if ((display_flags(name) & tagged) != 0)
		put("tag");
	if (is_exported(name))
		put("export");
	if ((attrs & attr_unique) != 0)
		put("unique");
	const uint8_t shown = display_flags(name);
	if ((shown & is_private) != 0) [[unlikely]] {
		put("hide-special");
		return n;
	}
	if ((shown & hidden) != 0)
		put("hide");
	if ((shown & hide_value) != 0)
		put("hideval");
	if (has_no_value(name) && shown == (hidden | hide_value) &&
	    (is_readonly(name) || name == "langinfo")) {
		put("special");
		return n;
	}
	if ((shown & hidden) != 0)
		return n;
	if (special_parameter(name) && !(v.is_hash() && computed_hash(name)))
		put("special");
	else if (v.is_hash() && computed_hash(name))
		put(name == "builtins" || name == "parameters" || name == "modules" || name == "sysparams" ||
		            name == "terminfo" || name == "history" || name == "functions_source" ||
		            name == "dis_functions_source" || name == "dis_builtins" || name.starts_with("job")
		        ? "readonly-hide-hideval-special"
		        : "hide-hideval-special");
	return n;
}

bool shell_state::set(std::string_view name, std::string_view value) {
	return set_variable(name, value, nullptr, 1);
}

bool shell_state::set(std::string_view name, std::string_view value, origin where,
                      size_t still_to_come) {
	return set_variable(name, value, &where, still_to_come);
}

bool shell_state::set_exported(std::string_view name, std::string_view value, origin where,
                               size_t still_to_come) {
	if (!set_variable(name, value, &where, still_to_come))
		return false;
	mark_assigned_exported(name);
	return true;
}

// The export half of both set_exported forms, after set_variable accepted the
// value. No entry is the line editor's name, which set_variable handed to the
// console and which has no flag to carry.
void shell_state::mark_assigned_exported(std::string_view name) {
	const auto it = _vars.find(name);
	if (it == nullptr || it->exported)
		return;
	it->exported = true;
	note_write(true);
}

// A scalar written to one of the arrays the shell itself shows; -1 for others.
[[gnu::noinline]] int shell_state::assign_shown_array(std::string_view name,
                                                      std::string_view value) {
	if (name.size() == 10)
		if (const int written = assign_statuses_scalar(name, value); written >= 0)
			return written;
	if (const zsh_array which = zsh_array_named(name);
	    which == zsh_array::none || which == zsh_array::signals)
		return -1;
	const std::string_view one[] = {value};
	return set_array(name, one) ? 1 : 0;
}

bool shell_state::set_variable(std::string_view name, std::string_view value, const origin* where,
                               size_t still_to_come) {
	// See `report_readonly`: the reason the LAST refused write gives, cleared on
	// every write so a refusal nobody reported cannot word a later one.
	t_refusal = nullptr;
	// ONE TEST FOR EVERY HOOK BELOW (#327): an ordinary name - nearly every
	// write a script makes - skips the editor's names, OPTIND, PATH, FUNCNEST
	// and the history settings in a switch on its length.
	const bool hooked = has_write_hook(name);
	if (hooked && kAssignedComputed.may_have(name) && assign_computed(name, value))
		return true;
	if (hooked && is_bash_option_list(name)) [[unlikely]]
		return false;
	// bash takes a write to $FUNCNAME and its like, and drops it.
	if (hooked && call_list_named(name) != call_list::none) [[unlikely]]
		return call_list_named(name) != call_list::version;
	// The line being edited (#186): a write is the console's to collect, and
	// outside a bound function it is refused - which every caller reports
	// through `report_readonly`, worded by the console's reason.
	if (hooked && _editor_console != nullptr) {
		editor_console::variable which{};
		if (editor_console::variable_named(name, which)) {
			// $CURSOR is an integer: what is written is an expression (#488).
			tl::small_string number;
			if (which == editor_console::variable::cursor && _editor_console->editing()) {
				if (!derive_value(attr_integer, 0, value, number, true))
					return false;
				value = number;
			}
			switch (_editor_console->write(which, value)) {
				case editor_console::outcome::ok:
					return true;
				case editor_console::outcome::not_editing:
					t_refusal = "not editing";
					return false;
				case editor_console::outcome::not_a_number:
					t_refusal = "not a number";
					return false;
			}
			return false;
		}
	}
	// `set -a`: every variable CREATED OR MODIFIED by an assignment is marked for
	// export. Applied here rather than at each assignment site so `x=1`, a `for`
	// loop's variable, `read`, and `${x=default}` all obey it - which is what dash
	// does, verified with `dash -a -c 'for i in 1; do sh -c "echo \${i-unset}"; done'`.
	const bool exported = _options.all_export;
	// A scalar written to $pipestatus is the Array's one element (#421).
	if (hooked) [[unlikely]]
		if (const int written = assign_shown_array(name, value); written >= 0)
			return written != 0;
	const auto it = _vars.find_own(name);
	if (it != nullptr) {
		// POSIX: a readonly variable cannot be assigned to. Refused here, in the
		// ONE place every assignment funnels through, so `x=1`, a `for` variable,
		// `read`, `getopts`, `${x=1}` and `$((x=1))` cannot each forget it.
		if (it->readonly)
			return false;
		// The hooks come after the readonly test, because an assignment that was
		// REFUSED must not restart getopts or forget the hashed commands as a side
		// effect of failing.
		if (hooked && !run_assignment_hooks(name, value)) [[unlikely]]
			return false;
		// `typeset -i`, `-u`, `-L` and the rest (#285), and a side of a tie
		// (#367): one byte test here is all a variable without them pays.
		if (hooked || (it->attrs & kSlowWriteAttributes) != 0) [[unlikely]] {
			if (const write_outcome r = write_slow(*it, name, value, where, hooked);
			    r != write_outcome::plain)
				return r == write_outcome::written;
		}
		// The environment moves unless the name was already in it with this
		// very value: `PATH="$PATH"` and a `cd .` rebuild nothing (#288).
		const bool unchanged = in_environment(*it) && it->value == value;
		// A scalar write over an Array makes the name a scalar again (#283),
		// except under ksharrays, where it is a write to `name[0]` (#345).
		if (it->array_slot != 0) [[unlikely]] {
			// bash's `h=v` on a hash is `h[0]=v` (#365), as `$h` is `${h[0]}`.
			if (_options.on(zsh_opt::opt::ksharrays))
				return holds_hash(*it) ? set_key(name, "0", value) : set_element(name, 1, value);
			release_array(*it);
		}
		if (value.size() >= tl::memory_limit::kCounted && !takes_large(&it->value, value.size()))
			[[unlikely]]
			return false;
		// Assigned into the string it has: a value that fits reuses its storage,
		// so a re-set allocates nothing (#276).
		it->value = value;
		it->exported = it->exported || exported;
		it->assigned = true;
		if (where != nullptr)
			it->where = *where;
		note_write(it->exported && !unchanged);
		return true;
	}
	if (hooked) [[unlikely]] {
		if (!run_assignment_hooks(name, value))
			return false;
		if (const write_outcome r = create_tied(name, value, where, exported);
		    r != write_outcome::plain)
			return r == write_outcome::written;
	}
	if (kReadonlyShown.may_have(name) && refuses_write(name)) [[unlikely]]
		return false;
	if (_options.on(zsh_opt::opt::posixidentifiers) && refuses_name(name)) [[unlikely]]
		return false;
	// Key and value built in the node, each copied once from the caller's bytes.
	if (value.size() >= tl::memory_limit::kCounted && !takes_large(nullptr, value.size()))
		[[unlikely]]
		return false;
	if (still_to_come > 1)
		_vars.reserve(_vars.size() + still_to_come);
	variable* const placed = _vars.try_emplace(name, value, exported).first;
	if (where != nullptr)
		placed->where = *where;
	note_write(exported);
	if (!_scope_marks.empty()) [[unlikely]]
		warn_created(name, creation::scalar);
	return true;
}

// zsh's warncreateglobal: an assignment in a function made a global. A local of
// a running call that was unset is that local again.
void shell_state::warn_created(std::string_view name, creation as) const {
	static constexpr auto warns = static_cast<size_t>(zsh_opt::row("warncreateglobal"));
	if (!zsh_option_on(warns) || _creates == creation::quiet || !like_zsh())
		return;
	// The shell's own.
	if (name == "!" || name == "OPTARG" || name == "MATCH" || name == "MBEGIN" || name == "MEND" ||
	    name == "TRY_BLOCK_ERROR" || name == "TRY_BLOCK_INTERRUPT")
		return;
	for (const shadowed& s : _shadowed)
		if (!s.layer && name_of(s) == name)
			return;
	const call_frame* f = _call_frame;
	while (f != nullptr && f->what != call_frame::kind::function)
		f = f->outer;
	const std::string_view in = f == nullptr ? std::string_view{} : f->name;
	report_zsh({}, "%s parameter %.*s created globally in function %.*s",
	           _creates == creation::numeric ? "numeric" : as == creation::array ? "array" : "scalar",
	           static_cast<int>(name.size()), name.data(), static_cast<int>(in.size()), in.data());
}

bool shell_state::set_exported(std::string_view name, std::string_view value) {
	const creation_hold declares{*this, creation::quiet};
	if (!set(name, value))
		return false;
	mark_assigned_exported(name);
	return true;
}

void shell_state::mark_exported(std::string_view name) {
	if (is_bash_option_list(name)) [[unlikely]]
		_exports_option_lists = true;
	const auto it = _vars.find(name);
	if (it != nullptr) {
		if (it->exported)
			return;
		it->exported = true;
		// Only a value enters the environment; a bare mark on an unset name or an
		// Array changes nothing a child sees.
		note_write(in_environment(*it));
		return;
	}
	if (hold_constant(name)) [[unlikely]]
		return mark_exported(name);
	// Exported and UNSET, which is the whole of POSIX's "the export attribute is
	// set for the given name whether or not it is set". The entry exists to hold
	// the flag, exactly as mark_readonly's does, and `assigned` false is what keeps
	// it from being a variable: lookup() reports it absent, so `${x-unset}` and
	// `${x:-empty}` stay distinguishable, and environment_block() leaves it out, so
	// a child sees NOTHING rather than `x=`. Measured: `dash -c 'export A; env'`
	// prints no A line, and `sh -c 'echo ${A-unset}'` under it says unset (#71).
	_vars.try_emplace(name, std::string_view{}, true, false, false);
}

void shell_state::unmark_exported(std::string_view name) {
	const auto it = _vars.find(name);
	if (it == nullptr || !it->exported)
		return;
	note_write(in_environment(*it));
	it->exported = false;
}

void shell_state::mark_readonly(std::string_view name) {
	const auto it = _vars.find(name);
	if (it != nullptr) {
		it->readonly = true;
		return;
	}
	if (hold_constant(name)) [[unlikely]]
		return mark_readonly(name);
	// Readonly and UNSET: the entry exists only to hold the flag, so lookup() and
	// the environment block both skip it until something assigns.
	_vars.try_emplace(name, std::string_view{}, false, true, false);
}

void shell_state::unmark_readonly(std::string_view name) {
	if (const auto it = _vars.find(name); it != nullptr)
		it->readonly = false;
}

bool shell_state::is_readonly(std::string_view name) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	return it != nullptr && it->readonly;
}

void shell_state::report_readonly(std::string_view who, std::string_view name) {
	// THE REASON A WRITE WAS REFUSED, which since #186 is not always readonly:
	// `BUFFER=x` at the prompt is refused because nothing is being edited. Every
	// writer already turns a false `set` into this call, so the wording rides
	// along from the refusal rather than through sixteen call sites that would
	// each have to learn a second reason.
	const char* why = t_refusal != nullptr ? t_refusal : "is read only";
	t_readonly_reported = t_refusal == nullptr;
	t_integer_reported = t_integer_refused && t_refusal != nullptr;
	t_integer_refused = false;
	t_refusal = nullptr;
	if (*why == '\0')
		return;
	// zsh's words under zshdiagnostics (#285, #329): `(eval):3: read-only
	// variable: r`, whichever builtin refused, and for a plain assignment too.
	if (g_diagnostic_state != nullptr &&
	    g_diagnostic_state->opts().on(zsh_opt::opt::zshdiagnostics)) {
		if (t_readonly_reported)
			report_zsh({}, "read-only variable: %.*s", static_cast<int>(name.size()),
			           name.data());
		else if (why == kNotAName)
			report_zsh({}, "%s: %.*s", why, static_cast<int>(name.size()), name.data());
		else if (why == kOddPairs)
			report_zsh(who, "%s", why);
		else
			report_zsh(who, "%.*s: %s", static_cast<int>(name.size()), name.data(), why);
		return;
	}
	if (t_readonly_reported && g_diagnostic_state != nullptr &&
	    g_diagnostic_state->current_emulation().shell == emulation::bash) {
		name = g_diagnostic_state->read_name(name);  // the variable, not its nameref
		why = who == "unset" ? "cannot unset: readonly variable" : "readonly variable";
	}
	if (who.empty()) {
		report("%.*s: %s", static_cast<int>(name.size()), name.data(), why);
		return;
	}
	report("%.*s: %.*s: %s",
	       static_cast<int>(who.size()), who.data(),
	       static_cast<int>(name.size()), name.data(), why);
}

// The parser read the name before posixidentifiers was on.
bool shell_state::refuses_name(std::string_view name) noexcept {
	for (const char c : name)
		if (static_cast<unsigned char>(c) >= 0x80) {
			t_refusal = kNotAName;
			return true;
		}
	return false;
}

bool shell_state::take_integer_report() noexcept {
	return std::exchange(t_integer_reported, false);
}

bool shell_state::takes_large(const tl::small_string* now, size_t size) {
	return (now != nullptr ? now->can_hold(size) : tl::memory_limit::has_room(size)) ||
	       refuse_large();
}

bool shell_state::refuse_large() {
	(void)tl::memory_limit::take();
	t_refusal_text.assign("too large: the shell may hold ");
	t_refusal_text.append(tl::decimal{static_cast<int64_t>(tl::memory_limit::mebibytes())});
	t_refusal_text.append(" MiB of memory");
	t_refusal = t_refusal_text.c_str();
	return false;
}

element_write shell_state::set_searched(std::string_view name, std::string_view subscript,
                                        arith_value& value) {
	if (is_keyed(name)) {
		// `h[(e)k]` is the key; what a search finds in a hash is not written.
		const size_t close = subscript.find(')');
		if (subscript.substr(0, close).find_first_of("rRiIkK") != std::string_view::npos)
			return element_write::ok;
		return set_keyed(name, subscript.substr(close + 1, subscript.size() - close - 2), value);
	}
	int64_t first = 0;
	int64_t last = 0;
	bool range = false;
	if (!find_subscript(name, subscript.substr(1, subscript.size() - 2), first, last, range))
		return element_write::refused;
	if (range)
		return element_write::bad_subscript;
	// find_subscript counts from 1, and the option may not.
	return set_element_value(name, first - (_options.on(zsh_opt::opt::ksharrays) ? 1 : 0), value);
}

bool shell_state::take_readonly_report() noexcept {
	const bool reported = t_readonly_reported;
	t_readonly_reported = false;
	return reported;
}

tl::vector<shell_state::variable_row> shell_state::variables() const {
	tl::vector<variable_row> rows;
	rows.reserve(_vars.size());
	_vars.for_each([&](std::string_view name, const variable& var) {
		variable_row row{name, var.value, var.assigned, var.exported, var.readonly, false, false, {}, {}};
		if (!var.assigned && is_nameref(var)) [[unlikely]] {
			row.is_reference = true;
			row.readonly = (var.attrs & attr_lower) != 0;
		}
		if (var.array_slot != 0) {
			row.is_array = true;
			row.elements = view_of(var);
			row.indices = indices_of(storage_of(var));
			if (hash_storage* const h = storage_of(var).hash(); h != nullptr) [[unlikely]] {
				row.is_hash = true;
				row.keys = hash_keys(*h);
			}
		}
		rows.push_back(row);
	});
	// The record behind $pipestatus / $PIPESTATUS (#421), unless a write's
	// entry stands in for it and was listed above.
	if (const std::string_view name = statuses_name(); !name.empty() && statuses_parameter(name)) {
		const auto it = _vars.find(name);
		if (it == nullptr || !it->assigned) {
			if (it != nullptr)
				tl::erase_if(rows, [&](const variable_row& r) { return r.name == name; });
			variable_row row{name, {}, true, false, it != nullptr && it->readonly, true, false,
			                 statuses_view(), {}};
			rows.push_back(row);
		}
	}
	if (const zsh_array which = zsh_array_named("signals"); which != zsh_array::none)
		rows.push_back({"signals", {}, true, false, false, true, false, zsh_array_view(which), {}});
	std::sort(rows.begin(), rows.end(),
	          [](const variable_row& a, const variable_row& b) { return a.name < b.name; });
	return rows;
}

bool shell_state::unset(std::string_view name) {
	name = read_name(name);
	if (name.size() == 10) [[unlikely]]
		unset_statuses(name);
	if (const zsh_array which = zsh_array_named(name); which != zsh_array::none) [[unlikely]] {
		if (which != zsh_array::signals)
			return set_array(name, {});
		_computed.signals_unset = true;
		return true;
	}
	if (const call_list calls = call_list_named(name); calls >= call_list::version && calls != call_list::none) [[unlikely]] {
		if (calls != call_list::version)
			t_refusal = "cannot unset";
		return false;
	}
	else if (calls != call_list::none) [[unlikely]]
		_call_lists_gone |= static_cast<uint8_t>(1u << static_cast<unsigned>(calls));
	if (kComputedNames.may_have(name) && is_bash_option_list(name)) [[unlikely]]
		return false;
	if (kComputedNames.may_have(name)) [[unlikely]] {
		if (const computed what = computed_named(name, current_emulation().shell);
		    what == computed::histchars) {
			// Both names go, and the default is back.
			const std::string_view other = name == "histchars" ? "HISTCHARS" : "histchars";
			if (const auto it = _vars.find(other); it != nullptr && !it->readonly) {
				note_write(in_environment(*it));
				erase_variable(it);
			}
		} else if (what != computed::none && !is_readonly(name)) {
			_computed.unset |= uint64_t{1} << static_cast<unsigned>(what);
		}
	}
	// POSIX: unsetting a readonly variable is an error. Checked before the OPTIND
	// hook, so a refused `unset OPTIND` does not restart getopts as a side effect
	// of failing.
	if (const auto it = _vars.find(name); it != nullptr) {
		if (it->readonly)
			return false;
		// Either side of a tie unsets both (#367); a user tie is gone with them.
		tie_view t;
		const bool hooked = has_write_hook(name);
		const bool tied = (hooked || (it->attrs & attr_tied) != 0) && tie_for(name, it, hooked, t);
		if (name == "OPTIND")
			_getopts_offset = 0, ++_optind_writes;  // same restart as an assignment; see set()
		if (name == "FUNCNEST")
			note_function_nest(nullptr);
		if (name == "GLOBIGNORE")
			note_globignore(nullptr);
		if (name == "BASH_XTRACEFD")
			note_trace_fd(nullptr, true);
		note_history_setting(name, nullptr);
		note_editor_setting(name);
		note_write(in_environment(*it));
		if (it->array_slot != 0)
			release_array(*it);
		if (it->attrs != 0)
			clear_attributes(*it, name);
		// zsh's special parameters stay exported: `unset PATH; PATH=/bin` is in
		// the environment again.
		const bool stays_exported = hooked && it->exported && like_zsh();
		if (hooked && name == "signals" && !is_local(name)) [[unlikely]]
			_computed.signals_unset = true;
		erase_variable(it);
		if (stays_exported)
			mark_exported(name);
		if (tied) [[unlikely]] {
			const std::string_view other = name == t.scalar ? t.array : t.scalar;
			const auto partner = _vars.find(other);
			if (partner != nullptr && (t.special || (partner->attrs & attr_tied) != 0)) {
				if (other == "PATH")
					_commands.clear();
				note_write(in_environment(*partner));
				if (partner->array_slot != 0)
					release_array(*partner);
				if (partner->attrs != 0)
					clear_attributes(*partner, other);
				erase_variable(partner);
			}
		}
		return true;
	}
	if (name == "OPTIND")
		_getopts_offset = 0, ++_optind_writes;
	return true;
}

// FUNCNEST's hook (#269), called from every write and unset of the variable so
// that a function call reads an int rather than the variable table. nullptr is
// an unset FUNCNEST.
void shell_state::note_function_nest(const std::string_view* value) noexcept {
	_function_nest_limit = kDefaultFunctionNest;
	if (value == nullptr)
		return;
	const numeric_result n = parse_integer(*value, numeric_site::function_nest_limit);
	if (n.status == numeric_parse::not_a_number)
		return;
	// zsh: "setting a negative value turns off the check".
	_function_nest_limit = n.value < 0 ? INT_MAX
	                                   : static_cast<int>(n.value);
}

// The hooks of an assignment to a name has_write_hook accepted, after the
// readonly test so a refused write runs none of them. False when the value is
// refused (a history count that is not one).
bool shell_state::run_assignment_hooks(std::string_view name, std::string_view value) {
	// Assigning OPTIND restarts getopts: the within-word position it kept beside
	// the index is discarded, so `OPTIND=1; getopts abc o` re-reads `-abc` from
	// its first letter instead of resuming at the letter it had reached. Every
	// assignment funnels through set_variable, so the hook cannot be bypassed by
	// `export OPTIND=1`, `${OPTIND=1}`, or a `read OPTIND`.
	if (name == "OPTIND")
		_getopts_offset = 0, ++_optind_writes;
	// POSIX: ANY assignment to PATH forgets every remembered command, even one
	// that leaves the value unchanged - `PATH="$PATH"` is the documented way to
	// make the shell see a newly installed command (yash simple-p.tst:249).
	if (name == "PATH")
		_commands.clear();
	if (name == "FUNCNEST")
		note_function_nest(&value);
	if (name == "GLOBIGNORE")
		note_globignore(&value);
	if (name == "BASH_XTRACEFD")
		note_trace_fd(&value, true);
	if (name == "HISTFILESIZE" && _emulation.shell == emulation::bash)
		cut_bash_history_file(*this, value);
	if (name == "HISTSIZE" && _emulation.shell == emulation::bash && _bash_tables != nullptr)
		limit_bash_history(*this, value);
	// A write to $pipestatus stands until the next record (#421).
	if (name.size() == 10 && name == statuses_name())
		_status_shadowed = true;
	// bash takes any text for HISTSIZE, a negative number for no limit.
	if (_emulation.shell != emulation::bash && refuse_history_value(name, value))
		return false;
	if (_ui_setting_check != nullptr && is_ui_setting(name)) [[unlikely]] {
		if (const char* const why = _ui_setting_check(name, value); why != nullptr) {
			t_refusal_text.assign("'");
			t_refusal_text.append(value);
			t_refusal_text.append("': ");
			t_refusal_text.append(std::string_view{why});
			t_refusal = t_refusal_text.c_str();
			return false;
		}
	}
	note_history_setting(name, &value);
	note_editor_setting(name);
	return true;
}

bool shell_state::refuse_history_value(std::string_view name, std::string_view value) {
	if (!is_count_variable(name))
		return false;
	std::uint64_t ignored = 0;
	if (parse_count(value, ignored))
		return false;
	t_refusal_text.assign("'");
	t_refusal_text.append(value);
	t_refusal_text.append("' is not a non-negative integer");
	t_refusal = t_refusal_text.c_str();
	return true;
}

void shell_state::note_editor_setting(std::string_view name) noexcept {
	if (is_editor_setting(name)) {
		++_editor_settings_generation;
	} else if (is_terminal_setting(name)) {
		++_terminal_settings_generation;
		note_context_change();
	} else if (is_ui_setting(name)) {
		++_ui_settings_generation;
	} else if (is_context_setting(name)) {
		note_context_change();
	}
}

void shell_state::note_history_setting(std::string_view name,
                                       const std::string_view* value) noexcept {
	if (!is_history_setting(name))
		return;
	++_history_settings_generation;
	if (name != "SAVEHIST")
		return;
	std::uint64_t count = 0;
	_save_history_set = value != nullptr && parse_count(*value, count);
	_save_history = _save_history_set ? count : 0;
}

bool shell_state::set_for_getopts(std::string_view name, std::string_view value) {
	if (set(name, value)) [[likely]]
		return true;
	variable* const v = _vars.find(name);
	if (v == nullptr || !v->readonly || !like_zsh() || _options.on(zsh_opt::opt::posixbuiltins))
		return false;
	_vars.touch(name);
	v->readonly = false;
	const bool ok = set(name, value);
	if (variable* const now = _vars.find(name); now != nullptr)
		now->readonly = true;
	return ok;
}

bool shell_state::set_optind(size_t index, size_t offset) {
	// set() clears the offset unconditionally, so the offset getopts wants to keep
	// is written back AFTER the index. Ordering, not redundancy.
	if (!set_for_getopts("OPTIND", tl::decimal{index}))
		return false;
	_getopts_offset = offset;
	return true;
}

void shell_state::enter_optind_frame(optind_frame& frame) {
	// OPTIND is 1 with no offset while no write has happened since the shell
	// last saw it so - at startup, and in a script that never runs getopts:
	// then a call costs two compares here and two on return.
	if (_optind_writes == _optind_one && _getopts_offset == 0) [[likely]] {
		frame.saved = frame.one = true;
		frame.writes = _optind_writes;
		return;
	}
	std::string_view value;
	if (!lookup("OPTIND", value))
		return;
	frame.saved = true;
	frame.offset = _getopts_offset;
	frame.value = value;
	if (value != "1" || _getopts_offset != 0)
		(void)set_for_getopts("OPTIND", std::string_view{"1"});
	_optind_one = frame.writes = _optind_writes;
}

void shell_state::leave_optind_frame(optind_frame& frame) {
	if (!frame.saved)
		return;
	const bool untouched = _optind_writes == frame.writes && _getopts_offset == 0;
	if (untouched && frame.one)
		return;
	const std::string_view caller = frame.one ? std::string_view{"1"} : frame.value.view();
	if (!untouched || caller != "1" || frame.offset != 0) {
		std::string_view value;
		if (!untouched && lookup("OPTIND", value) && value == caller &&
		    _getopts_offset == frame.offset)
			return;
		(void)set_for_getopts("OPTIND", caller);
		_getopts_offset = frame.offset;
		if (caller == "1" && frame.offset == 0)
			_optind_one = _optind_writes;
	}
}

bool shell_state::is_exported(std::string_view name) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	return it != nullptr && it->exported;
}

bool shell_state::lookup_exported(std::string_view name, std::string_view& value) const {
	const auto it = _vars.find(name);
	if (it == nullptr || !it->exported)
		return false;
	if (it->assigned && it->array_slot == 0 && !answered_by_editor(name)) [[likely]] {
		value = it->value;
		return true;
	}
	// The editor's four names, an exported LINENO nobody assigned, an Array.
	return lookup(name, value);
}

bool shell_state::answered_by_editor(std::string_view name) const noexcept {
	editor_console::variable which{};
	return _editor_console != nullptr && editor_console::variable_named(name, which);
}

// The one table of POSIX shell options.
//
// Ordered as POSIX lists them in `set`: the lettered options by letter, then the
// three that have a `-o` spelling and no letter at all. That order is what `$-`
// and `set -o` print in, and it has to be STABLE - set-p.tst's round-trip diffs
// one `set -o` listing against another.
//
// `h` is the one lettered option POSIX gives no `-o` name; dash rejects the letter
// outright and fails both hashondef cases in option-p.tst, so accepting and
// reporting it is a deliberate divergence in lesh's favour.
namespace {
using options = shell_state::options;
// At namespace scope rather than inside option_table() so the zsh rows' homes
// (below, "LOCAL_OPTIONS ...") are built from it at compile time.
constexpr std::array<shell_state::option_descriptor, shell_state::kOptionCount> kOptionTable = {{
	{'a', "allexport", &options::all_export},
	{'b', "notify",    &options::notify},
	{'C', "noclobber", &options::no_clobber},
	{'e', "errexit",   &options::exit_on_error},
	{'f', "noglob",    &options::no_glob},
	{'h', "",          &options::hash_all},
	{'m', "monitor",   &options::monitor},
	{'n', "noexec",    &options::no_exec},
	{'u', "nounset",   &options::error_on_unset},
	{'v', "verbose",   &options::verbose},
	{'x', "xtrace",    &options::trace},
	// lesh's own editor switches (#262), alphabetically among the
	// letterless names for the reason `leshnici` gives below.
	{'\0', "autosuggest", &options::autosuggest},
	{'\0', "emacs",     &options::emacs},
	{'\0', "highlight", &options::highlight},
	{'\0', "ignoreeof", &options::ignore_eof},
	// `leshnici` is lesh's own and has no letter (#165). It sits with the
	// letterless names, alphabetically among them, because that is the order
	// this half of the table already keeps and set-p.tst's round trip only
	// needs it STABLE. A name POSIX does not have is listed by `set -o` all
	// the same: a shell that accepts an option must say what it holds, which
	// is the rule the four inert POSIX ones above are here under.
	{'\0', "leshnici",  &options::leshnici},
	{'\0', "nolog",     &options::no_log},
	{'\0', "pipefail",  &options::pipefail},
	{'\0', "sound",     &options::sound},
	{'\0', "vi",        &options::vi},
	// `zsh` was a row here (#283) until #329 made `set -o zsh` mean
	// `emulate zsh`: an alias for a preset is not a value `set +o` could
	// list and restore.
}};
} // namespace

bool shell_state::sound_on() const noexcept { return _options.sound && sound::supported(); }

bool shell_state::sound_enabled() noexcept {
	if (_options.sound && !sound::supported())
		_options.sound = false;
	return _options.sound;
}

bool shell_state::sound_refused(bool enable) const noexcept {
	return enable && !_options.sound && !sound::supported();
}

const std::array<shell_state::option_descriptor, shell_state::kOptionCount>&
shell_state::option_table() noexcept {
	return kOptionTable;
}

bool shell_state::apply_option_letter(options& o, char letter, bool enable) {
	for (const auto& row : option_table()) {
		if (row.letter != '\0' && row.letter == letter) {
			write_option(o, row.field, enable);
			return true;
		}
	}
	return false;
}

bool shell_state::apply_option_name(options& o, std::string_view name, bool enable) {
	for (const auto& row : option_table()) {
		if (!row.name.empty() && row.name == name) {
			write_option(o, row.field, enable);
			return true;
		}
	}
	return false;
}

// zsh's `$-`: its own letters (zsh_opt::kLetters) and those it shares with
// `set`, in the order of the characters. Worked out at compile time, since rc
// files ask `$-` for its `i`.
struct flag_letter {
	char letter;
	bool own;     // a row of zsh_opt, on when it equals `on`; else one of kOptionTable
	bool on;
	uint8_t row;  // kInteractive for `i`
};
constexpr uint8_t kInteractive = 255;
constexpr auto kFlagLetters = [] {
	std::array<flag_letter, 'y' - '0' + 1> all{};
	for (char letter = '0'; letter <= 'y'; ++letter) {
		flag_letter& to = all[static_cast<size_t>(letter - '0')];
		bool on = true;
		if (const std::string_view name = zsh_opt::option_of_letter(letter, on); !name.empty()) {
			to = {letter, true, on, static_cast<uint8_t>(zsh_opt::row(name))};
		} else if (letter == 'i') {
			to = {letter, false, true, kInteractive};
		} else if (letter != 'b') {  // `notify`, which is `5`
			for (size_t row = 0; row < kOptionTable.size(); ++row)
				if (kOptionTable[row].letter == letter)
					to = {letter, false, true, static_cast<uint8_t>(row)};
		}
	}
	return all;
}();
static_assert(zsh_opt::kLeshTable.size() + zsh_opt::kTable.size() < kInteractive);

// Kept until an option changes: the same options give the same letters.
std::string_view shell_state::zsh_flags() const {
	zsh_flags_kept& kept = _zsh_flags;
	const uint8_t shell = _interactive ? 2 : 1;
	if (kept.shell == shell && kept.recorded == _recorded_options &&
	    std::memcmp(&kept.opts, &_options, sizeof _options) == 0) [[likely]]
		return {kept.text, kept.size};
	kept.size = 0;
	for (const flag_letter& flag : kFlagLetters) {
		if (flag.letter == '\0')
			continue;
		const bool on = flag.own ? zsh_option_on(flag.row) == flag.on
		              : flag.row == kInteractive ? _interactive
		                                         : _options.*kOptionTable[flag.row].field;
		if (on)
			kept.text[kept.size++] = flag.letter;
	}
	static_assert(kFlagLetters.size() <= sizeof kept.text);
	kept.shell = shell;
	kept.recorded = _recorded_options;
	std::memcpy(static_cast<void*>(&kept.opts), &_options, sizeof _options);
	return {kept.text, kept.size};
}

// `$-`: the letters of the options currently on.
//
// POSIX leaves the order unspecified, so the table's order is used - stable rather
// than arbitrary, because option-p.tst and set-p.tst both `grep` this string and a
// reordering between two calls would be a real bug.
//
// `i` is not in the table: interactive is not a `set` option, but POSIX lists it
// among the flags `$-` reports and dash prints it, so it is appended here.
std::string_view shell_state::option_flags() const {
	if (like_zsh())
		return zsh_flags();
	_option_flags.clear();
	if (current_emulation().shell == emulation::bash) {
		join_bash_flags(*this, _option_flags);
		return _option_flags;
	}
	for (const auto& row : option_table())
		if (row.letter != '\0' && _options.*row.field)
			_option_flags.push_back(row.letter);
	if (_interactive)
		_option_flags.push_back('i');
	return _option_flags;
}

// --- arrays (#283) ------------------------------------------------------------

shell_state::array_storage& shell_state::make_array(variable& v) {
	if (v.array_slot != 0) {
		array_storage& a = storage_of(v);
		// A hash that becomes an indexed Array lets its entries go (#365).
		a.drop_extra();
		// Emptied, not freed: a reassignment that fits reuses both blocks.
		a.bytes.clear();
		a.ends.clear();
		return a;
	}
	if (!_free_array_slots.empty()) {
		v.array_slot = _free_array_slots.back();
		_free_array_slots.pop_back();
	} else {
		_arrays.emplace_back();
		v.array_slot = static_cast<uint32_t>(_arrays.size());
	}
	// A scalar that becomes an Array leaves no value behind.
	v.value.clear();
	array_storage& a = storage_of(v);
	a.bytes.clear();
	a.ends.clear();
	return a;
}

void shell_state::release_array(variable& v) noexcept {
	array_storage& a = storage_of(v);
	a.drop_extra();
	// A slot keeps its blocks for the next Array to reuse - unless they are big
	// enough that holding them for a name that may never come back is the cost.
	constexpr size_t kKeep = 64 * 1024;
	if (a.bytes.capacity() > kKeep || a.ends.capacity() * sizeof(uint32_t) > kKeep) {
		tl::vector<char>().swap(a.bytes);
		tl::vector<uint32_t>().swap(a.ends);
	} else {
		a.bytes.clear();
		a.ends.clear();
	}
	_free_array_slots.push_back(v.array_slot);
	v.array_slot = 0;
}

template <typename Write>
[[gnu::noinline, gnu::cold]] bool shell_state::write_derived(std::string_view name,
                                                             std::span<const std::string_view> list,
                                                             Write write) {
	const bool pairs = is_hash(name);
	const uint8_t attrs = attributes(name);
	// Copied first: the arithmetic can write to the Array the list views.
	tl::vector<tl::small_string> values;
	for (const std::string_view e : list)
		values.emplace_back(e);
	for (size_t i = pairs ? 1 : 0; i < values.size(); i += pairs ? 2 : 1) {
		const tl::small_string raw{values[i].view()};
		if (!derive_value(attrs, 0, raw, values[i], true, 10))
			return false;
	}
	tl::vector<std::string_view> derived;
	for (const tl::small_string& v : values)
		derived.push_back(v.view());
	const bool was = std::exchange(_writes_derived, true);
	const bool ok = write(std::span<const std::string_view>{derived.data(), derived.size()});
	_writes_derived = was;
	return ok;
}

shell_state::variable* shell_state::array_target(std::string_view name, bool& created) {
	t_refusal = nullptr;
	created = false;
	// The line being edited has four scalar names and no arrays.
	if (_editor_console != nullptr) {
		editor_console::variable which{};
		if (editor_console::variable_named(name, which)) {
			t_refusal = "attempt to assign array value to non-array";
			return nullptr;
		}
	}
	auto it = _vars.find_own(name);
	if (it != nullptr && (it->readonly || (it->display & is_private) != 0)) [[unlikely]] {
		if (it->readonly)
			return nullptr;
		if (it->array_slot == 0) {
			t_refusal = "attempt to assign array value to non-array";
			return nullptr;
		}
	}
	const bool hooked = has_write_hook(name);
	if (hooked && it == nullptr) [[unlikely]]
		if (variable* const seeded = seed_zsh_array(name); seeded != nullptr)
			return seeded;
	// `pipestatus[2]=7` writes into the record as it stands (#421).
	if (hooked && name.size() == 10 && seed_status_entry(name)) [[unlikely]]
		it = _vars.find(name);
	// The scalar side of a tie takes no Array, as in zsh (#367).
	if (hooked || (it != nullptr && (it->attrs & attr_tied) != 0)) [[unlikely]] {
		if (it != nullptr && is_nameref(*it)) {
			if (const std::string_view end = followed(name); end != name)
				return array_target(end, created);
			const std::string_view target = it->value;
			report("`%.*s': not a valid identifier", static_cast<int>(target.size()), target.data());
			t_refusal = "";
			return nullptr;
		}
		if (tie_view t; tie_for(name, it, hooked, t) && name == t.scalar) {
			t_refusal = "attempt to assign array value to non-array";
			return nullptr;
		}
	}
	// The hooks every write runs, after the readonly test as set_variable's are.
	if (hooked) [[unlikely]] {
		if (name.size() == 13 && call_list_named(name) == call_list::version)
			return nullptr;
		if (name == "OPTIND")
			_getopts_offset = 0, ++_optind_writes;
		if (name == "PATH")
			_commands.clear();
		if (name == "FUNCNEST")
			note_function_nest(nullptr);
		note_editor_setting(name);
	}
	// A hook's Array (#368): `precmd_functions` and the rest mark their hook
	// as possibly in use. Past the ten bytes of `_functions` itself.
	if (name.size() > 10 && name.ends_with("_functions")) [[unlikely]]
		_hook_arrays |= hook_bit(name.substr(0, name.size() - 10));
	if (it != nullptr) {
		// An Array is never in the environment, so an exported scalar about to
		// become one leaves it (#288). Bumped here, before the write, because
		// every Array writer passes through; one that is then refused costs a
		// spare rebuild and nothing else.
		note_write(in_environment(*it));
		it->exported = it->exported || _options.all_export;
		// An Array carries -U and no value attribute (#285): zsh's `typeset
		// -R10 a=(x y)` justifies nothing.
		if ((it->attrs & kValueAttributes) != 0) [[unlikely]] {
			const bool bash = _options.on(zsh_opt::opt::basharrays);
			if (bash && !_writes_derived) {
				t_refusal = kDeriveFirst;
				return nullptr;
			}
			const uint8_t keep = bash ? it->attrs : it->attrs & (attr_unique | attr_tied);
			clear_attributes(*it, name);
			it->attrs = keep;
		}
		return it;
	}
	if (kReadonlyShown.may_have(name) && refuses_write(name)) [[unlikely]]
		return nullptr;
	if (_options.on(zsh_opt::opt::posixidentifiers) && refuses_name(name)) [[unlikely]]
		return nullptr;
	note_write(false);
	variable* const placed = _vars.try_emplace(name, std::string_view{}, _options.all_export).first;
	placed->assigned = false;  // fill_array assigns it, or nothing does
	if (!_scope_marks.empty()) [[unlikely]]
		warn_created(name, creation::array);
	created = true;
	return placed;
}

// Whether the shell has the memory (#493) for an Array to come to `bytes` bytes in
// `entries` elements, whose storage grows as `tl::vector`'s does.
bool shell_state::has_room_for(const array_storage* now, size_t bytes, size_t entries) noexcept {
	const auto grows = [](size_t wanted, size_t capacity) {
		return wanted <= capacity ? 0 : std::max(wanted, capacity * 2);
	};
	return tl::memory_limit::has_room(
		grows(bytes, now != nullptr ? now->bytes.capacity() : 0) +
		sizeof(uint32_t) * grows(entries, now != nullptr ? now->ends.capacity() : 0));
}

bool shell_state::fill_array(variable& v, std::span<const std::string_view> elements,
                             bool append) {
	// The size is checked before anything is written, so a refusal leaves the
	// name exactly as it was.
	const bool onto_array = append && v.assigned && v.array_slot != 0;
	const bool onto_scalar = append && v.assigned && v.array_slot == 0;
	size_t count = elements.size();
	size_t total = 0;
	if (onto_array) {
		count += storage_of(v).ends.size();
		total += storage_of(v).bytes.size();
	} else if (onto_scalar) {
		count += 1;
		total += v.value.size();
	}
	// The count first: a refused list is never read.
	if (count > kMaxArrayElements) {
		t_refusal = "array too large";
		return false;
	}
	for (const std::string_view e : elements)
		total += e.size();
	if (total + count * sizeof(uint32_t) >= tl::memory_limit::kCounted) [[unlikely]] {
		if (total > UINT32_MAX) {
			t_refusal = "array too large";
			return false;
		}
		if (!has_room_for(onto_array ? &storage_of(v) : nullptr, total, count))
			return refuse_large();
	}
	array_storage* a = nullptr;
	if (onto_array) {
		a = &storage_of(v);
		if (index_storage* const g = a->gaps(); g != nullptr) [[unlikely]] {
			// On from the highest index (#349), which may be the last there is.
			const uint64_t end = indices_of(*a).end();
			if (elements.size() > (uint64_t{1} << 63) - end) {
				t_refusal = "bad array subscript";
				return false;
			}
			for (size_t i = 0; i < elements.size(); ++i)
				g->at.push_back(static_cast<int64_t>(end + i));
		}
	} else if (onto_scalar) {
		// `s=x; s+=(y z)` is `(x y z)`: the scalar becomes the first element.
		const tl::small_string scalar = std::move(v.value);
		a = &make_array(v);
		a->bytes.reserve(total);
		a->ends.reserve(count);
		a->bytes.append(scalar.data(), scalar.size());
		a->ends.push_back(static_cast<uint32_t>(a->bytes.size()));
	} else {
		a = &make_array(v);
		// Exactly once, so an Array of N elements costs the same two blocks
		// whatever N is - and a reassignment that fits costs none.
		a->bytes.reserve(total);
		a->ends.reserve(count);
	}
	for (const std::string_view e : elements) {
		a->bytes.append(e.data(), e.size());
		a->ends.push_back(static_cast<uint32_t>(a->bytes.size()));
	}
	v.assigned = true;
	return true;
}

bool shell_state::set_array(std::string_view name, std::span<const std::string_view> elements) {
	bool created = false;
	variable* v = array_target(name, created);
	if (v == nullptr)
		return t_refusal == kDeriveFirst && write_derived(name, elements, [&](auto list) {
			return set_array(name, list);
		});
	if (holds_hash(*v)) [[unlikely]]
		return fill_hash(*v, elements, false);
	if (created && kZshHashNames.may_have(name)) [[unlikely]] {
		erase_variable(v);
		if (computed_hash(name))
			return fill_computed_hash(name, elements, false);
		v = array_target(name, created);
	}
	if (fill_array(*v, elements, false)) {
		if ((v->attrs & attr_unique) != 0) [[unlikely]]
			make_unique(*v);
		after_array_write(name, *v);
		return true;
	}
	if (created)
		erase_variable(_vars.find(name));
	else if (_seeded_array != zsh_array::none) [[unlikely]]
		take_zsh_array(name);
	return false;
}

bool shell_state::append_array(std::string_view name, std::span<const std::string_view> elements) {
	bool created = false;
	variable* v = array_target(name, created);
	if (v == nullptr)
		return t_refusal == kDeriveFirst && write_derived(name, elements, [&](auto list) {
			return append_array(name, list);
		});
	if (holds_hash(*v)) [[unlikely]]
		return fill_hash(*v, elements, true);
	if (created && kZshHashNames.may_have(name)) [[unlikely]] {
		erase_variable(v);
		if (computed_hash(name))
			return fill_computed_hash(name, elements, true);
		v = array_target(name, created);
	}
	if (fill_array(*v, elements, true)) {
		if ((v->attrs & attr_unique) != 0) [[unlikely]] {
			const auto count = static_cast<uint32_t>(storage_of(*v).ends.size());
			make_unique(*v, count - static_cast<uint32_t>(elements.size()), count);
		}
		after_array_write(name, *v);
		return true;
	}
	if (created)
		erase_variable(_vars.find(name));
	else if (_seeded_array != zsh_array::none) [[unlikely]]
		take_zsh_array(name);
	return false;
}

shell_state::variable* shell_state::element_target(std::string_view name, bool& created,
                                                   element_home& made) {
	variable* v = array_target(name, created);
	if (v == nullptr) {
		// `BUFFER[-1]=x` is a write to its characters, as any scalar's (#488).
		if (answered_by_editor(name)) [[unlikely]]
			t_refusal = kScalarRefusal;
		return nullptr;
	}
	if (v->assigned && v->array_slot == 0) {
		t_refusal = kScalarRefusal;
		return nullptr;
	}
	// A hash's subscripts are keys, written through set_key (#365).
	if (holds_hash(*v)) [[unlikely]] {
		t_refusal = "attempt to set slice of associative array";
		return nullptr;
	}
	if (!v->assigned) {
		made = v->array_slot == 0 ? element_home::now_array : element_home::now_assigned;
		if (v->array_slot == 0)
			(void)make_array(*v);
		v->assigned = true;
	}
	return v;
}

bool shell_state::replace_elements(array_storage& a, size_t first, size_t last,
                                   std::span<const std::string_view> with) {
	const size_t count = a.ends.size();
	const size_t at = first < count ? first : count;  // where the run starts now
	const size_t pad = first > count ? first - count : 0;
	const size_t removed = pad != 0 ? 0 : (last < count ? last : count) - at;
	const size_t added = pad + with.size();
	if (count - removed + added > kMaxArrayElements) {
		t_refusal = "array too large";
		return false;
	}
	const size_t begin = at == 0 ? 0 : a.ends[at - 1];
	const size_t end = at + removed == 0 ? 0 : a.ends[at + removed - 1];
	size_t inserted = 0;
	for (const std::string_view e : with)
		inserted += e.size();
	const size_t total = a.bytes.size() - (end - begin) + inserted;
	if (const size_t entries = count - removed + added;
	    total + entries * sizeof(uint32_t) >= tl::memory_limit::kCounted) [[unlikely]] {
		if (total > UINT32_MAX) {
			t_refusal = "array too large";
			return false;
		}
		if (!has_room_for(&a, total, entries))
			return refuse_large();
	}
	// A value read out of this very Array - `f[1]=$f[2]` - views the bytes the
	// move below shifts, so it is copied out first. Rare, and the one case that
	// pays for a copy.
	tl::vector<tl::string> held;
	const char* const lo = a.bytes.data();
	const char* const hi = lo + a.bytes.size();
	for (const std::string_view e : with) {
		if (!e.empty() && e.data() < hi && e.data() + e.size() > lo) {
			held.reserve(with.size());
			for (const std::string_view one : with)
				held.emplace_back(one);
			break;
		}
	}

	// Growing an Array that holds something at least doubles the block, so filling
	// one with `a[n]=x` copies each element a constant number of times (#478).
	// The first elements get exactly what they need, as in fill_array.
	const auto make_room = [count](auto& block, size_t wanted) {
		if (count != 0 && wanted > block.capacity())
			block.reserve(std::max(wanted, 2 * block.capacity()));
	};

	// The bytes: the tail moved once, then the new elements written in.
	const size_t tail = a.bytes.size() - end;
	if (inserted > end - begin) {
		make_room(a.bytes, total);
		a.bytes.resize(total);
		std::memmove(a.bytes.data() + begin + inserted, a.bytes.data() + end, tail);
	} else {
		std::memmove(a.bytes.data() + begin + inserted, a.bytes.data() + end, tail);
		a.bytes.resize(total);
	}
	size_t put = begin;
	for (size_t i = 0; i < with.size(); ++i) {
		const std::string_view e = held.empty() ? with[i] : std::string_view{held[i]};
		if (!e.empty())
			std::memcpy(a.bytes.data() + put, e.data(), e.size());
		put += e.size();
	}

	// The ends: the tail's offsets moved by the byte delta, the new ones filled in.
	const size_t old_tail = count - at - removed;
	const auto shift = static_cast<int64_t>(inserted) - static_cast<int64_t>(end - begin);
	if (added > removed) {
		make_room(a.ends, count - removed + added);
		a.ends.resize(count - removed + added);
		std::memmove(a.ends.data() + at + added, a.ends.data() + at + removed,
		             old_tail * sizeof(uint32_t));
	} else {
		std::memmove(a.ends.data() + at + added, a.ends.data() + at + removed,
		             old_tail * sizeof(uint32_t));
		a.ends.resize(count - removed + added);
	}
	for (size_t i = at + added; i < at + added + old_tail; ++i)
		a.ends[i] = static_cast<uint32_t>(static_cast<int64_t>(a.ends[i]) + shift);
	size_t offset = begin;
	for (size_t i = 0; i < pad; ++i)
		a.ends[at + i] = static_cast<uint32_t>(offset);
	for (size_t i = 0; i < with.size(); ++i) {
		offset += with[i].size();
		a.ends[at + pad + i] = static_cast<uint32_t>(offset);
	}
	return true;
}

namespace {

// A 1-based write index, negatives counted back from `count`. False, worded,
// for one that lands at 0 or before the start.
bool write_position(int64_t index, size_t count, size_t& out) noexcept {
	const int64_t resolved = index < 0 ? static_cast<int64_t>(count) + 1 + index : index;
	if (static_cast<uint64_t>(resolved) - 1 >= shell_state::kMaxArrayElements) [[unlikely]] {
		t_refusal = resolved < 1 && index != zsh_opt::kHighestIndex
		                ? "assignment to invalid subscript range"
		                : "array too large";
		return false;
	}
	out = static_cast<size_t>(resolved);
	return true;
}

} // namespace

shell_state::index_storage& shell_state::open_gaps(array_storage& a) {
	if (index_storage* const there = a.gaps(); there != nullptr)
		return *there;
	auto* const made = new index_storage;
	made->at.resize(a.ends.size());
	for (size_t i = 0; i < made->at.size(); ++i)
		made->at[i] = static_cast<int64_t>(i);
	a.extra = made;
	return *made;
}

bool shell_state::put_index(array_storage& a, int64_t index, std::string_view value) {
	const std::string_view one[] = {value};
	const size_t count = a.ends.size();
	const array_indices gapped = indices_of(a);
	const bool past = static_cast<uint64_t>(index) >= (gapped.count != 0 ? gapped.end() : count);
	const size_t at = past ? count
	                       : gapped.count != 0 ? gapped.position(index) : static_cast<size_t>(index);
	const bool there = !past && (gapped.count == 0 || gapped.at[at] == index);
	if (!replace_elements(a, at, there ? at + 1 : at, one))
		return false;
	if (there || (gapped.count == 0 && at == static_cast<size_t>(index)))
		return true;
	if (gapped.count == 0) {
		a.ends.pop_back();  // the elements before the new one
		index_storage& made = open_gaps(a);
		a.ends.push_back(static_cast<uint32_t>(a.bytes.size()));
		made.at.push_back(index);
		return true;
	}
	index_storage& g = *a.gaps();
	g.at.insert(g.at.begin() + at, &index, &index + 1);
	if (g.at.back() == static_cast<int64_t>(count))
		a.drop_extra();
	return true;
}

void shell_state::remove_index(array_storage& a, int64_t index) {
	const size_t count = a.ends.size();
	const array_indices gapped = indices_of(a);
	if (gapped.count != 0 ? !gapped.has(index) : static_cast<uint64_t>(index) >= count)
		return;
	const size_t at = gapped.count != 0 ? gapped.position(index) : static_cast<size_t>(index);
	if (gapped.count != 0 || at + 1 != count) {
		index_storage& g = open_gaps(a);
		g.at.erase(g.at.begin() + at);
		if (g.at.empty() || g.at.back() == static_cast<int64_t>(count) - 2)
			a.drop_extra();
	}
	(void)replace_elements(a, at, at + 1, {});
}

bool shell_state::fill_gaps(array_storage& a) {
	const index_storage* const g = a.gaps();
	if (g == nullptr)
		return true;
	const uint64_t end = indices_of(a).end();
	if (end > kMaxArrayElements) {
		t_refusal = "array too large";
		return false;
	}
	// An empty element ends where the one before it does. From the back, so an
	// offset is read before its place is written.
	size_t i = a.ends.size();
	a.ends.resize(static_cast<size_t>(end));
	size_t next = static_cast<size_t>(end);
	while (i-- != 0) {
		const uint32_t stop = a.ends[i];
		for (const auto from = static_cast<size_t>(g->at[i]); next > from;)
			a.ends[--next] = stop;
	}
	while (next != 0)
		a.ends[--next] = 0;
	a.drop_extra();
	return true;
}

// `f[i]=v` where indices count: into a gapped Array, and any write bash makes
// that opens a gap, counts from the end or turns a scalar (`v` null) into an
// Array.
[[gnu::noinline, gnu::cold]] bool shell_state::splice_by_index(std::string_view name, variable* v,
                                                              int64_t first,
                                                              std::string_view value) {
	const bool scalar = v == nullptr;
	const uint64_t end = scalar ? 1
	                     : storage_of(*v).gaps() != nullptr ? indices_of(storage_of(*v)).end()
	                                                        : storage_of(*v).ends.size();
	const int64_t index = zsh_opt::index_named(first, end);
	if (index < 0) {
		t_refusal = _options.on(zsh_opt::opt::basharrays) ? "bad array subscript"
		                                                  : "assignment to invalid subscript range";
		return false;
	}
	tl::string held;  // `s[1]=$s` reads the value the change below moves
	if (scalar) {
		held.assign(value);
		value = held.view();
		t_refusal = nullptr;
		bool created = false;
		v = array_target(name, created);
		if (v == nullptr || !fill_array(*v, {}, true))
			return false;
	}
	if (!put_index(storage_of(*v), index, value))
		return false;
	if ((v->attrs & attr_unique) != 0) [[unlikely]]
		make_unique(*v);
	after_array_write(name, *v);
	return true;
}

// zsh's write to a scalar's characters: the text before character `first`,
// then `with`, then the text from character `last` on - each clamped to the
// value, so `x[-10]=P` prepends, `x[10]=y` appends, and `x[3,1]=Z` on `abc` is
// `abZbc`, as zsh has them. `append` puts `with` after character `first`
// instead of in its place. Out of line: the Array write never comes here.
[[gnu::noinline, gnu::cold]] bool shell_state::splice_scalar(std::string_view name,
                                                            std::string_view value, int64_t first,
                                                            int64_t last, std::string_view with,
                                                            bool append) {
	const auto n = static_cast<int64_t>(grapheme::characters(value));
	const int64_t start = first < 0 ? n + 1 + first : first;
	const int64_t stop = last < 0 ? n + 1 + last : last;
	if (first == 0) {
		t_refusal = "assignment to invalid subscript range";
		return false;
	}
	const auto at = [&](int64_t chars) {
		chars = chars < 0 ? 0 : chars > n ? n : chars;
		return grapheme::advance_characters(value, 0, static_cast<size_t>(chars));
	};
	const size_t tail = append ? at(start) : at(stop);
	tl::string out{value.substr(0, append ? tail : at(start - 1))};
	out.append(with);
	out.append(value.substr(tail));
	return set(name, out.view());
}

// The write element_target refused because the name is a scalar, done to its
// characters where zsh does that: one value, and not under basharrays.
[[gnu::noinline, gnu::cold]] bool shell_state::write_scalar_characters(
	std::string_view name, int64_t first, int64_t last, std::span<const std::string_view> with,
	bool append) {
	std::string_view scalar;
	if (t_refusal != kScalarRefusal || with.size() != 1 ||
	    opts().on(zsh_opt::opt::basharrays) || !lookup(name, scalar))
		return false;
	t_refusal = nullptr;
	const tl::string held{scalar};
	return splice_scalar(name, held.view(), first, last, with[0], append);
}

bool shell_state::splice(std::string_view name, int64_t first, int64_t last,
                         std::span<const std::string_view> with, bool list) {
	if (first != last) {
		first = zsh_opt::range_side(first);
		last = zsh_opt::range_side(last);
	}
	bool created = false;
	element_home made = element_home::was_there;
	variable* v = element_target(name, created, made);
	if (v == nullptr) {
		if (t_refusal == kDeriveFirst) {
			// bash looks at the subscript before the value: `declare -i a; a[-9]=1+`.
			// A name with no value counts back from one element.
			if (first == last && first < 0 && _options.on(zsh_opt::opt::basharrays) &&
			    element_index(name, first) < 0) {
				parameter_value now;
				if (first != -1 || (lookup_value(name, now) && now.is_array)) {
					t_refusal = "bad array subscript";
					return false;
				}
			}
			return write_derived(name, with,
			                     [&](auto values) { return splice(name, first, last, values); });
		}
		if (t_refusal == kScalarRefusal && with.size() == 1 && _options.on(zsh_opt::opt::basharrays))
			return splice_by_index(name, nullptr, first, with[0]);
		return !list && write_scalar_characters(name, first, last, with, false);
	}
	const auto undo = [&] {
		if (made == element_home::was_there)
			return;
		if (made == element_home::now_array)
			release_array(*v);
		v->assigned = false;
		if (created)
			erase_variable(_vars.find(name));
	};
	array_storage& a = storage_of(*v);
	const size_t count = a.ends.size();
	// Two tests for the gaps (#349): one for an Array that has them, and one,
	// for a subscript past the append, for a write that would open one.
	if (a.extra != nullptr || static_cast<uint64_t>(first) > count + 1) [[unlikely]] {
		if (first == last && with.size() == 1 &&
		    (a.extra != nullptr || _options.on(zsh_opt::opt::basharrays))) {
			// bash: a declared name with no value counts back from one element.
			if (first == -1 && made == element_home::now_array && (!created || is_local(name)))
				first = 1;
			const bool ok = splice_by_index(name, v, first, with[0]);
			if (!ok)
				undo();
			return ok;
		}
		if (a.extra != nullptr) {
			if (!fill_gaps(a))
				return false;
			return splice(name, first, last, with);
		}
	}
	size_t from = 0;
	bool ok = write_position(first, count, from);
	if (ok) {
		const int64_t to = last < 0 ? static_cast<int64_t>(count) + 1 + last : last;
		// `a > b` is an insertion before `a`: nothing replaced.
		const size_t upto = to < static_cast<int64_t>(from) ? from - 1 : static_cast<size_t>(to);
		ok = replace_elements(a, from - 1, upto, with);
	}
	if (!ok)
		undo();
	if (ok && (v->attrs & attr_unique) != 0) [[unlikely]] {
		// The new elements, with the empty ones that fill a gap before them.
		const size_t at = std::min(from - 1, count);
		make_unique(*v, static_cast<uint32_t>(at),
		            static_cast<uint32_t>(from - 1 + with.size()));
	}
	if (ok || _seeded_array != zsh_array::none)
		after_array_write(name, *v);
	return ok;
}

bool shell_state::set_element(std::string_view name, int64_t index, std::string_view value) {
	const std::string_view one[] = {value};
	return splice(name, index, index, one);
}

bool shell_state::append_element(std::string_view name, int64_t index, std::string_view value) {
	parameter_value now;
	tl::string joined;
	const bool set = lookup_value(name, now);
	if (set && !now.is_array && !opts().on(zsh_opt::opt::basharrays)) [[unlikely]] {
		const tl::string held{now.scalar};
		return splice_scalar(name, held.view(), index, index, value, true);
	}
	if (set && now.is_array) {
		const int64_t at = element_index(name, index);
		const array_indices gapped = lookup_indices(name);
		if (has_element(name, at))
			joined.assign(now.elements[gapped.count != 0 ? gapped.position(at)
			                                             : static_cast<uint32_t>(at)]);
	} else if (set && zsh_opt::index_named(index, 1) == 0) {
		joined.assign(now.scalar);  // bash's `s[0]+=v` (#349)
	}
	if ((attributes(name) & attr_integer) != 0 && !joined.empty()) [[unlikely]] {
		joined.append("+(");
		joined.append(value);
		joined.push_back(')');
	} else {
		joined.append(value);
	}
	return set_element(name, index, joined);
}

bool shell_state::put_listed(std::string_view name, const int64_t* written, std::string_view value,
                             bool append, uint64_t& next) {
	const int64_t at = written != nullptr
	                       ? element_index(name, zsh_opt::subscript_index(*written, true))
	                   : next <= INT64_MAX ? static_cast<int64_t>(next) : -1;
	if (at < 0) {
		t_refusal = "bad array subscript";
		return false;
	}
	next = static_cast<uint64_t>(at) + 1;
	const int64_t subscript = zsh_opt::subscript_index(at, true);
	return append ? append_element(name, subscript, value) : set_element(name, subscript, value);
}

bool shell_state::clear_element(std::string_view name, int64_t index) {
	auto it = _vars.find(name);
	if (it == nullptr) [[unlikely]]
		it = seed_zsh_array(name);
	if (it == nullptr || it->array_slot == 0 || holds_hash(*it))
		return true;
	if (it->readonly)
		return false;
	const int64_t at = element_index(name, index);
	if (!has_element(name, at)) {
		if (_seeded_array != zsh_array::none) [[unlikely]]
			take_zsh_array(name);
		return true;
	}
	if (!put_index(storage_of(*it), at, {}))
		return false;
	if ((it->attrs & attr_unique) != 0) [[unlikely]]
		make_unique(*it);
	after_array_write(name, *it);
	return true;
}

bool shell_state::remove_element(std::string_view name, int64_t index) {
	t_refusal = nullptr;
	variable* const it = _vars.find_own(name);
	if (it == nullptr || it->array_slot == 0)
		return true;
	if (it->readonly)
		return false;
	const int64_t at = element_index(name, index);
	if (at < 0) {
		t_refusal = "bad array subscript";
		return false;
	}
	remove_index(storage_of(*it), at);
	after_array_write(name, *it);
	return true;
}

bool shell_state::is_array(std::string_view name) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	if ((it == nullptr || !it->assigned) &&
	    (statuses_parameter(name) || call_list_named(name) != call_list::none ||
	     zsh_array_named(name) != zsh_array::none)) [[unlikely]]
		return true;
	return it != nullptr && it->array_slot != 0;
}

size_t shell_state::array_length(std::string_view name) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	if ((it == nullptr || !it->assigned) && statuses_parameter(name)) [[unlikely]]
		return _status_count;
	if (it == nullptr || !it->assigned) [[unlikely]] {
		if (call_list_named(name) != call_list::none)
			return call_stack(call_list_named(name)).count;
		if (const zsh_array which = zsh_array_named(name); which != zsh_array::none)
			return zsh_array_view(which).count;
		return 0;
	}
	if (it->array_slot == 0)
		return 0;
	const array_storage& a = storage_of(*it);
	const hash_storage* const h = a.hash();
	return h != nullptr ? h->map.size() : a.ends.size();
}

int64_t shell_state::element_index(std::string_view name, int64_t subscript) const {
	const array_indices gapped = lookup_indices(name);
	return zsh_opt::index_named(subscript, gapped.count != 0 ? gapped.end() : array_length(name));
}

bool shell_state::has_element(std::string_view name, int64_t index) const {
	const array_indices gapped = lookup_indices(name);
	return gapped.count != 0 ? gapped.has(index)
	                         : index >= 0 && static_cast<uint64_t>(index) < array_length(name);
}

array_indices shell_state::lookup_indices(std::string_view name) const {
	const auto it = _vars.find(read_name(name));
	return it != nullptr && it->array_slot != 0 ? indices_of(storage_of(*it)) : array_indices{};
}

void shell_state::names_starting(std::string_view prefix, tl::string& names) const {
	tl::vector<std::string_view> found;
	for (const variable_row& row : variables())
		if (row.assigned && row.name.starts_with(prefix))
			found.push_back(row.name);
	for (const computed_row& r : kComputedRows)
		if (std::string_view ignored; r.name.starts_with(prefix) && _vars.find(r.name) == nullptr &&
		                              lookup_computed(r.name, ignored))
			found.push_back(r.name);
	std::sort(found.begin(), found.end());
	for (const std::string_view name : found) {
		names.append(name);
		names.push_back(' ');
	}
}

bool shell_state::expand_prompt(std::string_view text, bool full, lesh::tl::string& out) const {
	prompt_attributes on;
	if (_zsh_tables != nullptr && _zsh_tables->shown.any())
		on = _zsh_tables->shown;
	runtime::expand_prompt(*this, text, full ? prompt_expansion::full : prompt_expansion::escapes,
	                       out, &on);
	// The expander reads through a const door; this is no variable of the script's.
	const_cast<shell_state*>(this)->leave_attributes(on);
	return true;
}

prompt_attributes shell_state::shown_attributes() const noexcept {
	return _zsh_tables != nullptr ? _zsh_tables->shown : prompt_attributes{};
}

void shell_state::leave_attributes(const prompt_attributes& now) {
	// The one builtin of a `$( )` that runs in the shell stands for a subshell.
	if (captured_output() != nullptr && layer_depth() == 0)
		return;
	if (now.any() || (_zsh_tables != nullptr && _zsh_tables->shown.any()))
		writable_zsh_tables().shown = now;
}

template <bool Whole>
[[gnu::always_inline]] inline bool shell_state::read_value(std::string_view name,
                                                           parameter_value& out) const {
	// ONE hash lookup for a variable, scalar or Array. The editor's four names
	// and LINENO are answered by lookup(), and none of them is an Array.
	const auto array = [&](const variable& v) {
		out.is_array = true;
		const array_storage& a = storage_of(v);
		if (a.extra != nullptr) [[unlikely]] {
			out.shape = a.extra->shape;
			if (hash_storage* const h = a.hash(); h != nullptr) {
				if constexpr (Whole)
					out.elements = hash_values(*h);
				return;
			}
		} else {
			out.shape = array_shape::dense;
		}
		out.elements = {a.bytes.data(), a.ends.data(), static_cast<uint32_t>(a.ends.size())};
	};
	if (!answered_by_editor(name)) {
		const auto it = _vars.find(name);
		if (it != nullptr && it->assigned) {
			if (it->array_slot != 0) {
				array(*it);
				return true;
			}
			out.is_array = false;
			out.shape = array_shape::dense;
			out.scalar = it->value;
			return true;
		}
		if (_vars.references() && is_reference(name)) [[unlikely]] {
			if (const std::string_view end = followed(name); end != name)
				return Whole ? lookup_value(end, out) : peek_value(end, out);
			out.is_array = false;
			out.shape = array_shape::dense;
			if constexpr (!Whole)
				return peek_reference(name, out);
			return lookup_reference(name, out.scalar);
		}
		if (name != "LINENO") {
			if (computed_hash(name)) [[unlikely]] {
				out.is_array = true;
				out.shape = array_shape::hash;
				if constexpr (!Whole)
					return true;
				const function_listing& l = computed_listing(name);
				out.elements = {l.values.data(), l.value_ends.data(),
				                static_cast<uint32_t>(l.value_ends.size())};
				return true;
			}
			if (name.size() == 10 && answer_statuses(name, out))
				return true;
			if (call_list_named(name) != call_list::none) [[unlikely]]
				return answer_calls(name, out);
			if (kZshArrayNames.may_have(name) && answer_zsh_array(name, out)) [[unlikely]]
				return true;
			if (name.size() == 1 && name[0] == '!' && like_zsh())
				out.scalar = "0";  // zsh's, before any job
			else if (!kComputedNames.may_have(name) || !lookup_computed(name, out.scalar)) [[likely]]
				return false;
			out.is_array = false;
			out.shape = array_shape::dense;
			return true;
		}
	}
	out.is_array = false;
	out.shape = array_shape::dense;
	if (lookup(name, out.scalar))
		return true;
	const auto it = _vars.find(name);
	if ((it == nullptr || !it->assigned) && computed_hash(name)) [[unlikely]] {
		out.is_array = true;
		out.shape = array_shape::hash;
		if constexpr (!Whole)
			return true;
		const function_listing& l = computed_listing(name);
		out.elements = {l.values.data(), l.value_ends.data(),
		                static_cast<uint32_t>(l.value_ends.size())};
		return true;
	}
	if ((it == nullptr || !it->assigned) && name.size() == 10 && answer_statuses(name, out))
		[[unlikely]] return true;
	if (it == nullptr || !it->assigned || it->array_slot == 0)
		return false;
	array(*it);
	return true;
}

// --- $FUNCNAME, $BASH_SOURCE and $BASH_LINENO (#469) -----------------------------

shell_state::call_list shell_state::find_call_list(std::string_view name) const {
	const call_list which = name == "FUNCNAME"      ? call_list::function
	                        : name == "BASH_SOURCE" ? call_list::source
	                        : name == "BASH_LINENO" ? call_list::line
	                        : name == "GROUPS"      ? call_list::groups
	                        : name == "DIRSTACK"    ? call_list::directories
	                        : name == "BASH_VERSINFO" ? call_list::version
	                        : name == "BASH_ARGC"     ? call_list::argument_counts
	                        : name == "BASH_ARGV"     ? call_list::arguments
	                                                : call_list::none;
	return current_emulation().shell == emulation::bash &&
	               (_call_lists_gone >> static_cast<unsigned>(which) & 1u) == 0
	           ? which
	           : call_list::none;
}

bool shell_state::called_from_trap(const call_frame& frame) noexcept {
	if (frame.pin.line == 0)
		return false;
	uint32_t level = 0;
	for (const call_frame* f = frame.outer; f != nullptr; f = f->outer)
		level += f->function != nullptr ? 1 : 0;
	return frame.pin.level == level;
}

uint32_t shell_state::line_of_call(const call_frame& frame) const noexcept {
	return called_from_trap(frame) ? frame.pin.line - 1 : line_of(*frame.caller);
}

void shell_state::push_call_arguments(char* const* args) {
	call_arguments& all = writable_bash_tables().arguments;
	uint32_t count = 0;
	for (; args[count] != nullptr; ++count)
		all.words.emplace_back(args[count]);
	all.counts.push_back(count);
}

void shell_state::pop_call_arguments() noexcept {
	call_arguments& all = _bash_tables->arguments;
	for (uint32_t left = all.counts.back(); left != 0; --left)
		all.words.pop_back();
	all.counts.pop_back();
}

void shell_state::note_trace_fd(const std::string_view* value, bool assigned) noexcept {
	if (_emulation.shell != emulation::bash)
		return;
	if (value == nullptr || value->empty()) {
		// Not a layer's, which is undone when it ends and leaves the shell's open.
		if (assigned && _trace_fd >= 0 && layer_depth() == 0)
			::close(_trace_fd);
		_trace_fd = -1;
		return;
	}
	const lesh::digit_run digits = lesh::scan_digits(*value, 10, INT32_MAX);
	if (digits.consumed == value->size() && ::fcntl(static_cast<int>(digits.value), F_GETFD) != -1)
		_trace_fd = static_cast<int>(digits.value);
	else
		report("BASH_XTRACEFD: %.*s: invalid value for trace file descriptor",
		       static_cast<int>(value->size()), value->data());
}

array_view shell_state::call_stack(call_list which) const {
	const bool counts = which == call_list::argument_counts;
	const bool given = counts || which == call_list::arguments;
	tl::vector<char>& bytes = given ? _argument_bytes : _call_bytes[static_cast<size_t>(which)];
	tl::vector<uint32_t>& ends = given ? _argument_ends : _call_ends[static_cast<size_t>(which)];
	bytes.clear();
	ends.clear();
	const auto add = [&](std::string_view text) {
		bytes.append(text.data(), text.size());
		ends.push_back(static_cast<uint32_t>(bytes.size()));
	};
	const auto all = [&](size_t count) {
		return array_view{bytes.data(), ends.data(), static_cast<uint32_t>(count)};
	};
	if (given) {
		uint32_t own = 0;
		while (_script_arguments != nullptr && _script_arguments[own] != nullptr)
			++own;
		if (_bash_tables != nullptr) {
			const call_arguments& calls = _bash_tables->arguments;
			for (size_t i = calls.counts.size(); counts && i-- > 0;)
				add(tl::decimal{calls.counts[i]}.view());
			for (size_t i = calls.words.size(); !counts && i-- > 0;)
				add(calls.words[i]);
		}
		if (counts)
			add(tl::decimal{own}.view());
		for (uint32_t i = own; !counts && i-- > 0;)
			add(_script_arguments[i]);
		return all(ends.size());
	}
	if (which == call_list::groups) {
		tl::vector<gid_t> groups;
		groups.resize(static_cast<size_t>(std::max(::getgroups(0, nullptr), 0)));
		const int count = ::getgroups(static_cast<int>(groups.size()), groups.data());
		// The process's own group leads, once.
		const gid_t own = ::getgid();
		add(tl::decimal{own}.view());
		for (int i = 0; i < count; ++i)
			if (groups[static_cast<size_t>(i)] != own)
				add(tl::decimal{groups[static_cast<size_t>(i)]}.view());
		return all(ends.size());
	}
	if (which == call_list::directories) {
		add(logical_working_directory());
		for (const tl::string& dir : directory_stack())
			add(dir);
		return all(ends.size());
	}
	if (which == call_list::version) {
		for (const std::string_view part : kBashVersion)
			add(part);
		std::string_view machine;
		(void)lookup_computed("MACHTYPE", machine);
		add(machine);
		return all(ends.size());
	}
	bool in_function = false;
	for (const call_frame* f = _call_frame; f != nullptr; f = f->outer) {
		if (f->what != call_frame::kind::function && f->what != call_frame::kind::file)
			continue;
		in_function = in_function || f->function != nullptr;
		if (which == call_list::function) {
			add(f->function != nullptr ? f->name : "source");
		} else if (which == call_list::line) {
			char digits[12];
			add({digits, static_cast<size_t>(
							 std::to_chars(digits, digits + sizeof digits, line_of_call(*f)).ptr -
							 digits)});
		} else {
			const std::string_view file =
				f->function != nullptr ? function_file(*f->function) : f->name;
			add(file.empty() ? _script_name.view() : file);
		}
	}
	// A script has one more frame, itself; `-c` and standard input have none.
	if (!is_command_string() && !reads_commands_from_stdin())
		add(which == call_list::function ? "main"
		    : which == call_list::line   ? "0"
		                                 : _script_name.view());
	// $FUNCNAME is there only while a function runs.
	const auto count = which == call_list::function && !in_function ? size_t{0} : ends.size();
	return {bytes.data(), ends.data(), static_cast<uint32_t>(count)};
}

[[gnu::noinline]] bool shell_state::answer_zsh_array(std::string_view name,
                                                     parameter_value& out) const {
	const zsh_array which = zsh_array_named(name);
	if (which == zsh_array::none)
		return false;
	out.is_array = true;
	out.shape = array_shape::dense;
	out.elements = zsh_array_view(which);
	return true;
}

bool shell_state::answer_calls(std::string_view name, parameter_value& out) const {
	const call_list which = call_list_named(name);
	const array_view all = call_stack(which);
	if (all.count == 0 && which != call_list::arguments)
		return false;
	out.is_array = true;
	out.shape = array_shape::dense;
	out.elements = all;
	return true;
}

// --- $pipestatus and $PIPESTATUS (#421) ----------------------------------------

std::string_view shell_state::statuses_name() const noexcept {
	switch (statuses_style()) {
		case status_style::zsh: return "pipestatus";
		case status_style::bash: return "PIPESTATUS";
		case status_style::none: break;
	}
	return {};
}

bool shell_state::answer_statuses(std::string_view name, parameter_value& out) const {
	if (!statuses_named(name))
		return false;
	out.is_array = true;
	out.shape = array_shape::dense;
	out.elements = statuses_view();
	return true;
}

int shell_state::assign_statuses_scalar(std::string_view name, std::string_view value) {
	if (name != statuses_name())
		return -1;
	if (const auto it = _vars.find(name); it != nullptr && it->readonly)
		return -1;
	// zsh's is an Array of the one value; bash's takes it as element 0.
	const std::string_view one[] = {value};
	const bool done = statuses_style() == status_style::zsh ? set_array(name, one)
	                                                        : set_element(name, 1, value);
	return done ? 1 : 0;
}

// $pipestatus is gone for good, as zsh's is; $PIPESTATUS until the next
// command records it again, as bash's.
void shell_state::unset_statuses(std::string_view name) {
	if (name != statuses_name())
		return;
	if (const auto it = _vars.find(name); it != nullptr && it->readonly)
		return;
	if (statuses_style() == status_style::zsh)
		_status_gone = true;
	else
		_status_count = 0;
	_status_shadowed = false;
}

bool shell_state::statuses_named(std::string_view name) const {
	switch (statuses_style()) {
		case status_style::zsh: return !_status_gone && name == "pipestatus";
		case status_style::bash: return _status_count != 0 && name == "PIPESTATUS";
		case status_style::none: break;
	}
	return false;
}

array_view shell_state::statuses_view() const {
	const int* const statuses = status_data();
	if (_status_view_count != _status_count ||
	    !std::equal(statuses, statuses + _status_count, _status_view_ints.data())) {
		_status_bytes.clear();
		_status_ends.clear();
		_status_view_ints.clear();
		_status_view_ints.append(statuses, _status_count);
		_status_view_count = _status_count;
		for (uint32_t i = 0; i < _status_count; ++i) {
			char digits[12];
			const auto [end, ec] = std::to_chars(digits, digits + sizeof digits, statuses[i]);
			_status_bytes.append(digits, static_cast<size_t>(end - digits));
			_status_ends.push_back(static_cast<uint32_t>(_status_bytes.size()));
		}
	}
	return {_status_bytes.data(), _status_ends.data(), _status_count};
}

void shell_state::record_statuses(std::span<const int> statuses) {
	if (_status_shadowed) [[unlikely]]
		drop_status_shadow();
	auto count = static_cast<uint32_t>(statuses.size());
	// zsh keeps MAX_PIPESTATS, 256; bash keeps them all.
	if (count > 256 && statuses_style() == status_style::zsh) [[unlikely]]
		count = 256;
	if (count <= kInlineStatuses) {
		std::copy_n(statuses.data(), count, _status_inline);
	} else {
		_status_more.clear();
		_status_more.append(statuses.data(), count);
	}
	_status_count = count;
}

shell_state::status_snapshot shell_state::save_statuses() const {
	status_snapshot saved;
	saved.count = _status_count;
	saved.shadowed = _status_shadowed;
	if (_status_count <= kInlineStatuses)
		std::copy_n(_status_inline, _status_count, saved.first);
	else
		saved.more.append(_status_more.data(), _status_count);
	return saved;
}

void shell_state::restore_statuses(const status_snapshot& saved) {
	// An entry a write made since the save goes (record_statuses drops it);
	// one that was there at the save stays, and a layer puts its value back.
	if (saved.shadowed)
		_status_shadowed = false;
	if (saved.count <= kInlineStatuses)
		record_statuses({saved.first, saved.count});
	else
		record_statuses({saved.more.data(), saved.count});
	_status_shadowed = saved.shadowed;
}

void shell_state::drop_status_shadow() {
	_status_shadowed = false;
	// After zsh's `unset pipestatus` the name is an ordinary one.
	if (_status_gone)
		return;
	const std::string_view name = statuses_name();
	if (name.empty())
		return;
	const auto it = _vars.find(name);
	if (it == nullptr)
		return;
	note_write(in_environment(*it));
	if (it->array_slot != 0)
		release_array(*it);
	if (it->attrs != 0)
		clear_attributes(*it, name);
	erase_variable(it);
}

bool shell_state::seed_status_entry(std::string_view name) {
	if (name != statuses_name())
		return false;
	_status_shadowed = true;
	if (!statuses_parameter(name) || _vars.find(name) != nullptr)
		return true;
	variable* const v = _vars.try_emplace(name, std::string_view{}, false).first;
	array_storage& a = make_array(*v);
	const array_view now = statuses_view();
	a.bytes.clear();
	a.ends.clear();
	if (now.count != 0) {
		a.bytes.append(now.bytes, now.ends[now.count - 1]);
		a.ends.append(now.ends, now.count);
	}
	v->assigned = true;
	return true;
}

bool shell_state::lookup_value(std::string_view name, parameter_value& out) const {
	return read_value<true>(name, out);
}

bool shell_state::peek_value(std::string_view name, parameter_value& out) const {
	return read_value<false>(name, out);
}

shell_state::saved_value shell_state::save_value(std::string_view name) const {
	name = read_name(name);
	saved_value saved;
	saved.name.assign(name);
	const auto it = _vars.find(name);
	if (it != nullptr) {
		saved.exported = it->exported;
		saved.readonly = it->readonly;
		saved.attrs = it->attrs;
	}
	if (it != nullptr && it->assigned && holds_hash(*it)) [[unlikely]] {
		saved.was_set = true;
		saved.was_array = true;
		saved.was_hash = true;
		const tl::insertion_map& map = storage_of(*it).hash()->map;
		for (size_t i = 0; i < map.slots(); ++i) {
			const tl::insertion_map::entry& e = map.at(i);
			if (!e.live)
				continue;
			for (const std::string_view part : {e.key.view(), e.value.view()}) {
				saved.bytes.append(part.data(), part.size());
				saved.ends.push_back(static_cast<uint32_t>(saved.bytes.size()));
			}
		}
		return saved;
	}
	if (it != nullptr && it->assigned && it->array_slot != 0) {
		saved.was_set = true;
		saved.was_array = true;
		const array_storage& a = storage_of(*it);
		saved.bytes = a.bytes;
		saved.ends = a.ends;
		if (const index_storage* const gaps = a.gaps(); gaps != nullptr) [[unlikely]]
			saved.indices = gaps->at;
		return saved;
	}
	std::string_view previous;
	saved.was_set = lookup(name, previous);
	if (saved.was_set)
		saved.value.assign(previous);
	// A number goes back whole, not as it was shown (#494).
	if ((saved.attrs & attr_integer) != 0) [[unlikely]]
		if (const attribute_extra* const extra = _attribute_extras.find(name); extra != nullptr)
			saved.value.assign(extra->number_text().view());
	return saved;
}

void shell_state::restore_value(saved_value&& saved) {
	// zsh puts the whole parameter back: `v=1 readonly v` and `v=1 export v`
	// leave v as it was. In the others what the command made of it stays.
	if (like_zsh() && !saved.readonly) [[unlikely]]
		if (const auto it = _vars.find(saved.name); it != nullptr) {
			it->readonly = false;
			if (!saved.exported)
				unmark_exported(saved.name);
			if (const auto added = static_cast<uint8_t>(it->attrs & ~saved.attrs & (attr_integer | attr_upper | attr_lower)); added != 0)
				(void)change_attributes(saved.name, 0, added, 0);
		}
	if (!saved.was_set) {
		std::ignore = unset(saved.name);
		return;
	}
	if (!saved.was_array) {
		std::ignore = set(saved.name, saved.value);
		if (saved.unexport)
			unmark_exported(saved.name);
		else if (saved.exported)
			mark_exported(saved.name);
		return;
	}
	if (saved.was_hash) [[unlikely]] {
		if (!make_hash(saved.name))
			return;
		const array_view pairs{saved.bytes.data(), saved.ends.data(),
		                       static_cast<uint32_t>(saved.ends.size())};
		tl::vector<std::string_view> list;
		list.reserve(pairs.count);
		for (uint32_t i = 0; i < pairs.count; ++i)
			list.push_back(pairs[i]);
		std::ignore = set_array(saved.name, {list.data(), list.size()});
		return;
	}
	bool created = false;
	variable* v = nullptr;
	if (_options.on(zsh_opt::opt::basharrays)) [[unlikely]] {
		const bool was = std::exchange(_writes_derived, true);  // the elements as they were
		v = array_target(saved.name, created);
		_writes_derived = was;
	} else {
		v = array_target(saved.name, created);
	}
	if (v == nullptr)
		return;
	array_storage& a = make_array(*v);
	a.bytes = std::move(saved.bytes);
	a.ends = std::move(saved.ends);
	if (!saved.indices.empty()) [[unlikely]] {
		auto* const gaps = new index_storage;
		gaps->at = std::move(saved.indices);
		a.extra = gaps;
	}
	v->assigned = true;
	note_repeats(*v);
	after_array_write(saved.name, *v);
}

// --- associative arrays (#365) ------------------------------------------------

void shell_state::hash_storage::refresh() {
	key_bytes.clear();
	key_ends.clear();
	value_bytes.clear();
	value_ends.clear();
	key_bytes.reserve(key_total);
	value_bytes.reserve(value_total);
	key_ends.reserve(map.size());
	value_ends.reserve(map.size());
	for (size_t i = 0; i < map.slots(); ++i) {
		const tl::insertion_map::entry& e = map.at(i);
		if (!e.live)
			continue;
		key_bytes.append(e.key.data(), e.key.size());
		key_ends.push_back(static_cast<uint32_t>(key_bytes.size()));
		value_bytes.append(e.value.data(), e.value.size());
		value_ends.push_back(static_cast<uint32_t>(value_bytes.size()));
	}
	fresh = true;
}

array_view shell_state::hash_values(hash_storage& h) noexcept {
	if (!h.fresh)
		h.refresh();
	return {h.value_bytes.data(), h.value_ends.data(), static_cast<uint32_t>(h.value_ends.size())};
}

array_view shell_state::hash_keys(hash_storage& h) noexcept {
	if (!h.fresh)
		h.refresh();
	return {h.key_bytes.data(), h.key_ends.data(), static_cast<uint32_t>(h.key_ends.size())};
}

bool shell_state::find_hash(std::string_view name) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	return it != nullptr && holds_hash(*it);
}

bool shell_state::hash_declared_only(std::string_view name) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	return it != nullptr && holds_hash(*it) && storage_of(*it).hash()->declared_only;
}

bool shell_state::make_hash(std::string_view name, bool declared) {
	if (const auto it = _vars.find(name); it != nullptr && holds_hash(*it)) {
		if (it->readonly)
			return false;
		it->assigned = true;
		return true;
	}
	// A side of a tie is a scalar or an indexed Array, never a hash.
	if (tie_view t; tie_of(name, t)) {
		t_refusal = "can't change type of a tied parameter";
		return false;
	}
	bool created = false;
	const bool was = std::exchange(_writes_derived, true);
	variable* v = array_target(name, created);
	_writes_derived = was;
	if (v == nullptr)
		return false;
	array_storage& a = make_array(*v);
	auto* const h = new hash_storage;
	h->declared_only = declared;
	a.extra = h;
	v->assigned = true;
	return true;
}

shell_state::variable* shell_state::hash_target(std::string_view name) {
	t_refusal = nullptr;
	const auto it = _vars.find(name);
	if (it == nullptr || !holds_hash(*it)) {
		t_refusal = "not an associative array";
		return nullptr;
	}
	if (it->readonly)
		return nullptr;
	it->assigned = true;
	return it;
}

bool shell_state::put_key(hash_storage& h, std::string_view key, std::string_view value,
                          bool append) {
	tl::small_string* const at = h.map.find(key);
	const size_t was = at != nullptr ? at->size() : 0;
	const size_t now = append ? was + value.size() : value.size();
	const size_t keys = h.key_total + (at != nullptr ? 0 : key.size());
	const size_t values = h.value_total - was + now;
	if (keys > UINT32_MAX || values > UINT32_MAX ||
	    (at == nullptr && h.map.size() >= kMaxArrayElements)) {
		t_refusal = "array too large";
		return false;
	}
	if (now >= tl::memory_limit::kCounted && !takes_large(at, now)) [[unlikely]]
		return false;
	tl::small_string* const slot = at != nullptr ? at : h.map.try_emplace(key).first;
	if (append)
		slot->append(value);
	else
		slot->assign(value);
	h.key_total = keys;
	h.value_total = values;
	h.fresh = false;
	h.declared_only = false;
	return true;
}

bool shell_state::fill_hash(variable& v, std::span<const std::string_view> pairs, bool append) {
	// zsh refuses an odd list; bash gives the last key an empty value.
	const bool odd = (pairs.size() & 1) != 0;
	if (odd && !_options.on(zsh_opt::opt::basharrays)) {
		t_refusal = kOddPairs;
		return false;
	}
	hash_storage& h = *storage_of(v).hash();
	if (append) {
		// The pairs may view this very hash (`h+=(c $h[a])`), whose entries a
		// write moves: copied first, which costs the new pairs and not the hash.
		tl::vector<tl::string> held;
		held.reserve(pairs.size());
		for (const std::string_view p : pairs)
			held.emplace_back(p);
		for (size_t i = 0; i + 1 < held.size(); i += 2)
			if (!put_key(h, held[i], held[i + 1], false))
				return false;
		if (odd && !put_key(h, held.back(), {}, false))
			return false;
		v.assigned = true;
		return true;
	}
	// A whole new list goes into a map of its own first, which the old entries
	// the pairs may view outlive, and which leaves the hash as it was when one
	// is refused.
	hash_storage fresh;
	for (size_t i = 0; i + 1 < pairs.size(); i += 2)
		if (!put_key(fresh, pairs[i], pairs[i + 1], false))
			return false;
	if (odd && !put_key(fresh, pairs.back(), {}, false))
		return false;
	h.clear();
	for (size_t i = 0; i < fresh.map.slots(); ++i) {
		const tl::insertion_map::entry& e = fresh.map.at(i);
		if (e.live)
			std::ignore = put_key(h, e.key, e.value, false);
	}
	h.declared_only = false;
	v.assigned = true;
	return true;
}

bool shell_state::fill_computed_hash(std::string_view name, std::span<const std::string_view> pairs,
                                     bool append) {
	const zsh_hash which = computed_hash_named(name);
	// zsh's `=` puts other aliases and named directories in place of the old
	// ones, but nothing takes a function, a command or an option away, and an
	// empty list changes nothing in any of them.
	const bool one_by_one = which == zsh_hash::options || which == zsh_hash::commands ||
	                        which == zsh_hash::functions;
	const bool written = one_by_one || which == zsh_hash::aliases ||
	                     which == zsh_hash::galiases || which == zsh_hash::saliases ||
	                     which == zsh_hash::nameddirs;
	if (!written) {
		// $dis_functions and the $dis_aliases three take an empty list, which
		// changes nothing; the rest, and a list here, are read-only.
		return pairs.empty() && (which == zsh_hash::dis_functions || which == zsh_hash::dis_aliases ||
		                         which == zsh_hash::dis_galiases || which == zsh_hash::dis_saliases);
	}
	if ((pairs.size() & 1) != 0) {
		t_refusal = kOddPairs;
		return false;
	}
	// The pairs may view the very table (`aliases=("${(@kv)aliases}")`).
	tl::vector<tl::string> held;
	held.reserve(pairs.size());
	for (const std::string_view p : pairs)
		held.emplace_back(p);
	if (!append && !one_by_one && !held.empty()) {
		const function_listing& was = computed_listing(name);
		tl::vector<tl::string> gone;
		for (uint32_t i = 0; i < was.key_ends.size(); ++i) {
			const uint32_t from = i == 0 ? 0 : was.key_ends[i - 1];
			const std::string_view key = was.keys.view().substr(from, was.key_ends[i] - from);
			bool stays = false;
			for (size_t k = 0; k < held.size() && !stays; k += 2)
				stays = held[k].view() == key;
			if (!stays)
				gone.emplace_back(key);
		}
		for (const tl::string& key : gone)
			unset_table_key(which, key.view());
	}
	for (size_t i = 0; i < held.size(); i += 2)
		if (!set_key(name, held[i].view(), held[i + 1].view(), false))
			return false;
	return true;
}

bool shell_state::set_key(std::string_view name, std::string_view key, std::string_view value,
                          bool append) {
	const zsh_hash table =
		kZshHashNames.may_have(name) ? computed_hash_named(name) : zsh_hash::none;
	if (table == zsh_hash::functions) [[unlikely]]
		return set_function_text(key, value, append);
	if (table != zsh_hash::options && table != zsh_hash::none) [[unlikely]]
		return set_table_key(table, key, value, append);
	if (table == zsh_hash::options) [[unlikely]] {
		if (value != "on" && value != "off") {
			report("invalid value: %.*s", static_cast<int>(value.size()), value.data());
			return false;
		}
		if (!set_option_word(*this, key, value == "on"))
			report("no such option: %.*s", static_cast<int>(key.size()), key.data());
		return true;
	}
	variable* const v = hash_target(name);
	if (v == nullptr)
		return false;
	if (key.empty() && _options.on(zsh_opt::opt::basharrays)) [[unlikely]] {
		t_refusal = "bad array subscript";
		return false;
	}
	if ((v->attrs & kValueAttributes) != 0 && !_writes_derived) [[unlikely]] {
		tl::string text;
		if (const tl::small_string* const was = storage_of(*v).hash()->map.find(key);
		    append && was != nullptr && (v->attrs & attr_integer) != 0) {
			text.append(was->view());
			text.append("+(");
			text.append(value);
			text.push_back(')');
			append = false;
		} else {
			text.append(value);
		}
		const tl::string at{key};
		const std::string_view pair[] = {at, text};
		return write_derived(name, pair,
		                     [&](auto list) { return set_key(name, list[0], list[1], append); });
	}
	hash_storage& h = *storage_of(*v).hash();
	// The key and value may view an entry of this hash (`h[$h[a]]=$h[b]`),
	// which an insert can move, so a write that inserts copies them first. A
	// write to a key that is there moves nothing but the bytes it replaces.
	if (tl::small_string* const at = h.map.find(key); at != nullptr && !append) {
		const size_t was = at->size();
		if (h.value_total - was + value.size() > UINT32_MAX) {
			t_refusal = "array too large";
			return false;
		}
		if (value.data() >= at->data() && value.data() < at->data() + was) {
			const tl::string held{value};
			at->assign(held.view());
		} else {
			at->assign(value);
		}
		h.value_total = h.value_total - was + value.size();
		h.fresh = false;
		h.declared_only = false;
		return true;
	}
	const tl::string held_key{key};
	const tl::string held_value{value};
	return put_key(h, held_key, held_value, append);
}

bool shell_state::unset_key(std::string_view name, std::string_view key) {
	const auto it = _vars.find(name);
	if ((it == nullptr || !it->assigned) && kZshHashNames.may_have(name)) [[unlikely]] {
		if (functions_parameter(name))
			unset_function(key);
		else
			unset_table_key(computed_hash_named(name), key);
		return true;
	}
	if (it == nullptr || !holds_hash(*it))
		return true;
	if (it->readonly)
		return false;
	hash_storage& h = *storage_of(*it).hash();
	if (const tl::small_string* const at = h.map.find(key); at != nullptr) {
		h.key_total -= key.size();
		h.value_total -= at->size();
		const tl::string held{key};  // the key may view the hash's own storage
		std::ignore = h.map.erase(held);
		h.fresh = false;
	}
	return true;
}

bool shell_state::lookup_keys(std::string_view name, const array_view& values,
                              array_view& out) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	if ((it == nullptr || !it->assigned) && computed_hash(name)) [[unlikely]] {
		const function_listing& l = computed_listing(name, values.bytes);
		out = {l.keys.data(), l.key_ends.data(), static_cast<uint32_t>(l.key_ends.size())};
		return true;
	}
	if (it == nullptr || !it->assigned || !holds_hash(*it))
		return false;
	out = hash_keys(*storage_of(*it).hash());
	return true;
}

bool shell_state::lookup_key(std::string_view name, std::string_view key,
                             std::string_view& out) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	if (it == nullptr && options_parameter(name)) [[unlikely]] {
		const option_query q = query_option(*this, key);
		if (q == option_query::unknown)
			return false;
		out = q == option_query::on ? "on" : "off";
		return true;
	}
	if (it == nullptr && functions_parameter(name)) [[unlikely]] {
		// This one function's text, not the listing of them all (#417): a script
		// asks `$+functions[name]` right after it has defined some.
		const function_definition* const def = _functions.find(key);
		if (def == nullptr)
			return false;
		_table_value.clear();
		append_function_text(_table_value, *def);
		out = _table_value.view();
		return true;
	}
	if ((it == nullptr || !it->assigned) && kZshHashNames.may_have(name)) [[unlikely]]
		return lookup_table_key(computed_hash_named(name), key, out);
	if (it == nullptr || !it->assigned || !holds_hash(*it))
		return false;
	const tl::small_string* const at = storage_of(*it).hash()->map.find(key);
	if (at == nullptr)
		return false;
	out = at->view();
	return true;
}

char** shell_state::environment_block() {
	if (_env_built == _export_gen && !_exports_option_lists)
		return _env_pointers.data();
	// Their values are asked for here: nothing holds them (start_as_bash).
	std::array<tl::string, 2> option_lists;
	if (_exports_option_lists) [[unlikely]]
		for (const bool set_names : {true, false}) {
			const std::string_view name = set_names ? "SHELLOPTS" : "BASHOPTS";
			const variable* const v = _vars.find(name);
			if (v == nullptr || !v->exported || !is_bash_option_list(name))
				continue;
			tl::string& entry = option_lists[set_names ? 0 : 1];
			entry.assign(name);
			entry.push_back('=');
			tl::string names;
			join_bash_options(*this, set_names, names);
			entry.append(names.view());
		}
	// Sized first, so the bytes are placed once and no pointer is taken into a
	// buffer that could still move.
	//
	// IN TABLE ORDER, which since #350 is the order the names were first set:
	// the inherited environment as it came, then what this shell added. The
	// node map's order was its hash order. Nothing reads the order - POSIX
	// leaves it unspecified, and every listing the shell prints (`set`,
	// `export -p`, `typeset -p`) sorts through variables().
	size_t bytes = 0;
	size_t count = 0;
	const auto each = [&](auto&& one) {
		_vars.for_each(one);
		// zsh: an exported private stays in the environment of what is called.
		if (_privates_aside != 0) [[unlikely]]
			for (const shadowed& record : _shadowed)
				if (record.is_private > kPrivate && record.existed)
					if (const variable* const over = _vars.find(name_of(record));
					    over == nullptr || !in_environment(*over))
						one(name_of(record), record.saved);
	};
	each([&](std::string_view name, const variable& var) {
		// An Array is never exported: zsh accepts `export f` on one and puts
		// nothing in the environment, and so does this (#283).
		if (!in_environment(var) &&
		    !(var.exported && is_nameref(var) && !var.value.view().empty()))
			return;
		bytes += name.size() + 1 + var.value.size() + 1;
		++count;
	});
	for (const tl::string& entry : option_lists)
		bytes += entry.empty() ? 0 : (++count, entry.size() + 1);
	_env_bytes.resize(bytes);
	_env_pointers.clear();
	_env_pointers.reserve(count + 1);
	char* at = _env_bytes.data();
	each([&](std::string_view name, const variable& var) {
		if (!in_environment(var) &&
		    !(var.exported && is_nameref(var) && !var.value.view().empty()))
			return;
		_env_pointers.push_back(at);
		std::memcpy(at, name.data(), name.size());
		at += name.size();
		*at++ = '=';
		std::memcpy(at, var.value.data(), var.value.size());
		at += var.value.size();
		*at++ = '\0';
	});
	for (const tl::string& entry : option_lists) {
		if (entry.empty())
			continue;
		_env_pointers.push_back(at);
		std::memcpy(at, entry.data(), entry.size());
		at += entry.size();
		*at++ = '\0';
	}
	_env_pointers.push_back(nullptr);
	_env_built = _export_gen;
	++_env_rebuilds;
	return _env_pointers.data();
}

namespace {

// The name of a `name=value` prefix entry, or empty for an entry with no `=`.
std::string_view prefix_name(std::string_view entry) noexcept {
	const size_t eq = entry.find('=');
	return eq == std::string_view::npos ? std::string_view{} : entry.substr(0, eq);
}

} // namespace

bool shell_state::accepts_write(std::string_view name) const {
	if (_editor_console != nullptr) {
		editor_console::variable which{};
		if (editor_console::variable_named(name, which))
			return false;
	}
	return !is_readonly(name);
}

bool shell_state::prefix_value(std::span<const std::string_view> prefix, std::string_view name,
                               std::string_view& out) const {
	// Last first: a repeated name takes its last value, as applying them in
	// order did.
	for (size_t i = prefix.size(); i-- > 0;) {
		if (prefix_name(prefix[i]) != name || name.empty())
			continue;
		if (!accepts_write(name))
			return false;
		out = prefix[i].substr(name.size() + 1);
		return true;
	}
	return false;
}

char** shell_state::environment_block(std::span<const std::string_view> prefix) {
	char** const base = environment_block();
	if (prefix.empty())
		return base;
	// Which entries count: a name the shell would assign, at its last
	// occurrence. Applying them in the child used to answer both questions -
	// set() refused the first and the later write overwrote the earlier.
	const auto counts = [&](size_t i) {
		const std::string_view name = prefix_name(prefix[i]);
		if (name.empty() || !accepts_write(name))
			return false;
		for (size_t j = i + 1; j < prefix.size(); ++j)
			if (prefix_name(prefix[j]) == name)
				return false;
		return true;
	};
	const auto overridden = [&](const char* entry) {
		for (size_t i = 0; i < prefix.size(); ++i) {
			const std::string_view name = prefix_name(prefix[i]);
			if (!name.empty() && std::strncmp(entry, name.data(), name.size()) == 0 &&
			    entry[name.size()] == '=' && counts(i))
				return true;
		}
		return false;
	};
	size_t bytes = 0;
	size_t added = 0;
	for (size_t i = 0; i < prefix.size(); ++i) {
		if (counts(i)) {
			bytes += prefix[i].size() + 1;
			++added;
		}
	}
	size_t inherited = 0;
	for (char** e = base; *e != nullptr; ++e)
		++inherited;
	_overlay_bytes.resize(bytes);
	_overlay_pointers.clear();
	_overlay_pointers.reserve(inherited + added + 1);
	for (char** e = base; *e != nullptr; ++e)
		if (!overridden(*e))
			_overlay_pointers.push_back(*e);
	char* at = _overlay_bytes.data();
	for (size_t i = 0; i < prefix.size(); ++i) {
		if (!counts(i))
			continue;
		_overlay_pointers.push_back(at);
		std::memcpy(at, prefix[i].data(), prefix[i].size());
		at += prefix[i].size();
		*at++ = '\0';
	}
	_overlay_pointers.push_back(nullptr);
	return _overlay_pointers.data();
}

// --- function scope and attributes (#285) -------------------------------------

namespace {

bool is_blank(char c) noexcept { return c == ' ' || c == '\t'; }

// Characters, not bytes: a UTF-8 continuation byte starts none.
size_t characters(std::string_view text) noexcept {
	size_t n = 0;
	for (const char c : text)
		n += (static_cast<unsigned char>(c) & 0xc0) != 0x80;
	return n;
}

// The byte offset at which character `index` starts; `text.size()` past the end.
size_t character_offset(std::string_view text, size_t index) noexcept {
	size_t at = 0;
	for (; at < text.size(); ++at) {
		if ((static_cast<unsigned char>(text[at]) & 0xc0) == 0x80)
			continue;
		if (index == 0)
			return at;
		--index;
	}
	return at;
}

// zsh's -L: leading blanks dropped (and zeros, with -Z), then cut or padded
// with blanks on the right to `width` characters.
void justify_left(tl::small_string& value, uint32_t width, bool drop_zeros) {
	std::string_view text = value;
	size_t from = 0;
	while (from < text.size() && (is_blank(text[from]) || (drop_zeros && text[from] == '0')))
		++from;
	text.remove_prefix(from);
	const size_t n = characters(text);
	if (n > width) {
		value.assign(text.substr(0, character_offset(text, width)));
		return;
	}
	value.assign(text);
	for (size_t i = n; i < width; ++i)
		value.push_back(' ');
}

// zsh's -R and -Z (params.c, getstrvalue): padded on the left to `width`, or
// cut to its last `width` characters. -Z pads with zeros when, past any
// leading blanks (and an integer's minus sign), a digit comes next - and pads
// AFTER those blanks and that sign, so ` 43` is ` 000000043` and an integer's
// `-42` is `-000000042`.
void justify_right(tl::small_string& value, uint32_t width, bool zeros, bool numeric) {
	const std::string_view text = value;
	const size_t n = characters(text);
	if (n >= width) {
		value.assign(text.substr(character_offset(text, n - width)));
		return;
	}
	size_t prefix = 0;
	bool zero = false;
	if (zeros) {
		size_t t = 0;
		while (t < value.size() && is_blank(value[t]))
			++t;
		if (numeric && t < value.size() && value[t] == '-')
			++t;
		if (numeric) {
			// And after an integer's base: `16#00002A`, `0x0000002A`.
			const std::string_view rest = std::string_view{value}.substr(t);
			const size_t hash = rest.find('#');
			if (hash != std::string_view::npos)
				t += hash + 1;
			else if (rest.size() > 1 && rest[0] == '0' && (rest[1] == 'x' || rest[1] == 'X'))
				t += 2;
		}
		prefix = t;
		zero = t < value.size() && (numeric || (value[t] >= '0' && value[t] <= '9'));
	}
	tl::small_string padded{text.substr(0, prefix)};
	for (size_t i = n; i < width; ++i)
		padded.push_back(zero ? '0' : ' ');
	padded.append(text.substr(prefix));
	value = std::move(padded);
}

// typeset -u / -l on a value that is not all ASCII (#397): Unicode's simple
// case mapping, into a copy because a character can change length. Out of line
// so derive_value's ASCII loop compiles as it did.
[[gnu::cold, gnu::noinline]] void change_case_beyond_ascii(tl::small_string& out, bool upper) {
	tl::small_string mapped;
	unicode::change_case(out.view(), upper ? unicode::case_change::upper : unicode::case_change::lower,
	                     [&](char m) { mapped.push_back(m); });
	out.assign(mapped.view());
}

} // namespace

bool shell_state::evaluate_number(std::string_view text, arith_value& out) {
	out = {};
	literal_base = 0;
	// Blank is zero, as `$((  ))` is.
	size_t first = 0;
	while (first < text.size() && (is_blank(text[first]) || text[first] == '\n'))
		++first;
	if (first == text.size())
		return true;
	arithmetic_result r;
	arithmetic_format format;
	evaluate_into(text, *this, arithmetic_mode() | arith_want_base, r, &format);
	if (!r.ok && r.assignment_refused) {
		t_refusal = "";  // reported where it happened
		return false;
	}
	if (!r.ok) {
		const char* const why = (arithmetic_mode() & arith_zsh) != 0 ? r.zsh_error : r.error;
		t_refusal_text.assign(why != nullptr ? why : "bad math expression");
		t_refusal = t_refusal_text.c_str();
		t_integer_refused = _options.on(zsh_opt::opt::basharrays);
		return false;
	}
	out = r.formatted && format.is_float ? arith_value::real(format.real) : arith_value{r.value};
	return true;
}

tl::small_string shell_state::attribute_extra::number_text() const {
	if (!holds_real)
		return raw;
	char text[kArithmeticTextMax];
	return tl::small_string{std::string_view{text, format_float(real(), 0, 0, text, sizeof text)}};
}

bool shell_state::derive_value(uint8_t attrs, uint32_t width, std::string_view raw,
                               tl::small_string& out, bool evaluate_integer, int8_t base) {
	if (evaluate_integer && (attrs & attr_integer) != 0) {
		arith_value number;
		if (!evaluate_number(raw, number))
			return false;
		out.assign(tl::decimal{number.as_integer()});
	} else {
		out.assign(raw);
	}
	if (base != 0 && base != 10 && (attrs & attr_integer) != 0) [[unlikely]] {
		// `typeset -i 16`: the number in its base, as `$(( [#16] x ))`
		// prints it - `16#FF`, `0xFF` under cbases.
		int64_t number = 0;
		const std::string_view text = out;
		const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
		if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size()) {
			arithmetic_format f{};
			f.base = static_cast<uint8_t>(base < 0 ? -base : base);
			f.bare = base < 0;
			f.c_bases = (_recorded_mode & arith_c_bases) != 0;
			f.octal_zeroes = _options.on(zsh_opt::opt::octalzeroes);
			char digits[kArithmeticTextMax];
			const size_t n = format_arithmetic(number, f, digits, sizeof digits);
			out.assign(std::string_view{digits, n});
		}
	}
	if ((attrs & (attr_lower | attr_upper)) != 0) {
		const bool upper = (attrs & attr_upper) != 0;
		// Branch-free, so it vectorises with the ASCII check folded in (#397).
		const unsigned char from = upper ? 'a' : 'A';
		unsigned char seen = 0;
		char* const bytes = out.data();
		const size_t size = out.size();
		for (size_t i = 0; i < size; ++i) {
			const auto c = static_cast<unsigned char>(bytes[i]);
			seen |= c;
			bytes[i] = static_cast<char>(c ^ (static_cast<unsigned char>(c - from) < 26 ? 0x20 : 0));
		}
		if ((seen & 0x80) != 0) [[unlikely]]
			change_case_beyond_ascii(out, upper);
	}
	if (width != 0) {
		if ((attrs & attr_left) != 0)
			justify_left(out, width, (attrs & attr_zero) != 0);
		else if ((attrs & (attr_right | attr_zero)) != 0)
			justify_right(out, width, (attrs & attr_zero) != 0, (attrs & attr_integer) != 0);
	}
	return true;
}

bool shell_state::set_with_attributes(variable& v, std::string_view name, std::string_view value) {
	auto found = _attribute_extras.find(name);
	if (found == nullptr)
		found = _attribute_extras.try_emplace(name).first;
	attribute_extra& extra = *found;
	// zsh: a -L, -R or -Z with no width takes the length of the first text assigned.
	const auto settle_width = [&] {
		if (extra.width == 0 && (v.attrs & (attr_left | attr_right | attr_zero)) != 0)
			extra.width = static_cast<uint32_t>(characters(value));
	};
	if ((v.attrs & attr_integer) != 0) {
		arith_value number;
		literal_base = 0;
		// Digits are the number they say, unless a math function's answer is this one.
		if (!value.empty() && value[0] >= '1' && value[0] <= '9' && value.size() < 19 &&
		    (_recorded_mode & arith_calls) == 0 &&
		    std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; }))
			std::from_chars(value.data(), value.data() + value.size(), number.i);
		else if (!evaluate_number(value, number))
			return false;
		// A math function the value called (#444) may have moved or unset the
		// variable; the number then goes in as a write of its own.
		if ((_recorded_mode & arith_calls) != 0 &&
		    (_vars.find(name) != &v || _attribute_extras.find(name) != &extra)) [[unlikely]] {
			char text[kArithmeticTextMax];
			return set(name, shown_value(number, text, sizeof text));
		}
		settle_width();
		if (extra.numeric_kind != 0) [[unlikely]] {
			extra.keep(number.as_double());
			_numbers |= numbers_apart;
			show_float(v, extra);
			return true;
		}
		// The number it came to is kept, so `typeset -p` prints `i=3` for
		// `i=1+2`, as zsh does.
		extra.keep(std::string_view{tl::decimal{number.as_integer()}});
		if (literal_base != 0 && extra.base == 0) [[unlikely]]
			extra.base = literal_base;
		show_integer(v, extra);
		return true;
	}
	settle_width();
	// The text as assigned is kept. `value` may view what `extra` holds.
	tl::small_string raw{value};
	extra.raw = std::move(raw);
	extra.holds_real = false;
	show(v, extra, extra.raw.view());
	return true;
}

std::string_view shell_state::attribute_extra::float_form(std::span<char> text) const noexcept {
	const size_t n = format_float(real(), numeric_kind, precision != 0 ? precision : 10, text.data(),
	                              text.size());
	return {text.data(), n};
}

void shell_state::show_float(variable& v, attribute_extra& extra) {
	char text[kFloatTextMax];
	show(v, extra, extra.float_form(text));
}

// A number as its variable shows it without a width: `1.23`, `16#FF`.
tl::small_string shell_state::plain_form(const attribute_extra& extra) {
	tl::small_string out;
	(void)derive_value(attr_integer, 0, extra.raw, out, false, extra.base);
	if (extra.holds_real) {
		attribute_extra shown = extra;
		// set_numeric_format may have taken the form away already.
		if (shown.numeric_kind == 0)
			shown.numeric_kind = 'f';
		char text[kFloatTextMax];
		out.assign(shown.float_form(text));
	}
	return out;
}

void shell_state::show_integer(variable& v, attribute_extra& extra) {
	const std::string_view text = extra.raw;
	if (v.attrs != attr_integer || (extra.base != 0 && extra.base != 10) || extra.width != 0 ||
	    v.array_slot != 0) [[unlikely]] {
		show(v, extra, text);
		return;
	}
	// A plain decimal is its own text.
	const bool same = in_environment(v) && v.value == text;
	v.value = text;
	v.exported = v.exported || _options.all_export;
	v.assigned = true;
	note_write(v.exported && !same);
}

void shell_state::show(variable& v, attribute_extra& extra, std::string_view text) {
	tl::small_string shown;
	const int8_t base = extra.numeric_kind == 0 ? extra.base : int8_t{0};
	(void)derive_value(v.attrs, extra.width, text, shown, false, base);
	if (base != 0 && base != 10) [[unlikely]] {
		if ((v.attrs & attr_integer) != 0)
			note_based(extra);
	} else if ((v.attrs & attr_integer) != 0 && shown.size() < text.size() &&
	           (_numbers & numbers_cut) == 0) [[unlikely]] {
		_numbers |= numbers_apart | numbers_cut;
		refresh_recorded_mode();
	}
	const bool unchanged = in_environment(v) && v.value == shown;
	if (v.array_slot != 0)
		release_array(v);
	v.value = std::move(shown);
	v.exported = v.exported || _options.all_export;
	v.assigned = true;
	note_write(v.exported && !unchanged);
}

void shell_state::refusal_was_reported() noexcept { t_refusal = ""; }

std::string_view shell_state::before_write(std::string_view name) {
	if (_vars.references()) {
		// A name with a hook is written by set(), which runs it: the caller
		// finds the nameref, which holds no value, and goes there.
		if (const std::string_view end = followed(name); !has_write_hook(end))
			name = end;
	}
	if (_vars.layers() != 0)
		save_binding(name);
	return name;
}

void shell_state::clear_attributes(variable& v, std::string_view name) noexcept {
	if ((v.attrs & kValueAttributes) != 0) {
		const auto it = _attribute_extras.find(name);
		if (it != nullptr)
			_attribute_extras.erase(it);
	}
	v.attrs = 0;
}

void shell_state::note_repeats(const variable& v) {
	if ((v.attrs & attr_unique) == 0 || v.array_slot == 0)
		return;
	if (std::find(_repeating_slots.begin(), _repeating_slots.end(), v.array_slot) ==
	    _repeating_slots.end())
		_repeating_slots.push_back(v.array_slot);
}

void shell_state::make_unique(variable& v, uint32_t first, uint32_t last) {
	array_storage& a = storage_of(v);
	const auto count = static_cast<uint32_t>(a.ends.size());
	if (a.gaps() != nullptr) [[unlikely]] {  // a -U Array has none (#349)
		a.drop_extra();
		first = 0;
		last = count;
	}
	if (!_repeating_slots.empty() && tl::erase(_repeating_slots, v.array_slot) != 0) {
		first = 0;
		last = count;
	}
	const array_view view{a.bytes.data(), a.ends.data(), count};
	tl::vector<uint32_t> repeats;
	find_repeats(count, first, last, [&view](uint32_t i) { return view[i]; }, repeats);
	if (repeats.empty())
		return;
	// The kept elements moved down over the repeats, in place.
	uint32_t kept = 0;
	uint32_t written = 0;
	uint32_t begin = 0;
	size_t next = 0;
	for (uint32_t i = 0; i < count; ++i) {
		const uint32_t end = a.ends[i];
		if (next < repeats.size() && repeats[next] == i) {
			++next;
		} else {
			if (written != begin)
				std::memmove(a.bytes.data() + written, a.bytes.data() + begin, end - begin);
			written += end - begin;
			a.ends[kept++] = written;
		}
		begin = end;
	}
	a.bytes.truncate(written);
	a.ends.truncate(kept);
}

// --- tied parameters (#367) ---------------------------------------------------

namespace {

// zsh's colonsplit: N separators are N+1 elements, so "" is one empty element.
template <typename Each>
void split_at(std::string_view value, char separator, Each&& each) {
	for (;;) {
		const size_t at = value.find(separator);
		if (at == std::string_view::npos) {
			each(value);
			return;
		}
		each(value.substr(0, at));
		value.remove_prefix(at + 1);
	}
}

// `value` without the elements equal to an earlier one: a write through a
// tied scalar that has -U.
tl::string unique_joined(std::string_view value, char separator) {
	tl::vector<std::string_view> pieces;
	split_at(value, separator, [&](std::string_view e) { pieces.push_back(e); });
	const auto count = static_cast<uint32_t>(pieces.size());
	tl::vector<uint32_t> repeats;
	find_repeats(count, 0, count, [&pieces](uint32_t i) { return pieces[i]; }, repeats);
	tl::string out;
	out.reserve(value.size());
	size_t next = 0;
	for (uint32_t i = 0; i < count; ++i) {
		if (next < repeats.size() && repeats[next] == i) {
			++next;
			continue;
		}
		if (i != 0)
			out.push_back(separator);
		out.append(pieces[i]);
	}
	return out;
}

} // namespace

bool shell_state::tie_for(std::string_view name, const variable* v, bool hooked,
                          tie_view& out) const {
	if (hooked && _special_ties && (v == nullptr || (v->display & hidden) == 0)) {
		std::string_view scalar, array;
		if (write_hooks::special_tie(name, scalar, array)) {
			out = {scalar, array, ':', true};
			return true;
		}
	}
	if (v == nullptr || (v->attrs & attr_tied) == 0)
		return false;
	for (const tie_entry& t : _ties) {
		if (t.scalar.view() == name || t.array.view() == name) {
			out = {t.scalar, t.array, t.separator, false};
			return true;
		}
	}
	return false;
}

// Out of line, so the plain write set_variable makes of every other name
// stays the size it was.
[[gnu::noinline]] shell_state::write_outcome
shell_state::write_slow(variable& v, std::string_view name, std::string_view value,
                        const origin* where, bool hooked) {
	if (is_nameref(v)) [[unlikely]]
		return write_reference(v, name, value, where);
	if (std::string_view partner;
	    hooked && _special_ties && write_hooks::prompt_partner(name, partner)) [[unlikely]]
		return write_prompt_pair(name, value, where, partner);
	if (tie_view t; tie_for(name, &v, hooked, t)) {
		if (where != nullptr)
			v.where = *where;
		return write_tied(v, name, value, t) ? write_outcome::written : write_outcome::refused;
	}
	if ((v.attrs & kValueAttributes) == 0 || v.array_slot != 0)
		return write_outcome::plain;
	if (where != nullptr)
		v.where = *where;
	return set_with_attributes(v, name, value) ? write_outcome::written : write_outcome::refused;
}

// zsh's prompt pairs are one parameter (prompt_partner): a write to either
// name is a write to both. Each name keeps its own export flag, and an unset
// of one leaves the other, as in zsh. The partner is written first: making
// either may move the table, so neither is held across the other's write.
[[gnu::noinline]] shell_state::write_outcome
shell_state::write_prompt_pair(std::string_view name, std::string_view value,
                               const origin* where, std::string_view partner) {
	const tl::string text{value};
	for (const std::string_view one : {partner, name}) {
		variable* v = _vars.find(one);
		if (v == nullptr) {
			v = _vars.try_emplace(one, std::string_view{}, _options.all_export).first;
		} else if (v->readonly) {
			if (one == partner)
				continue;
			return write_outcome::refused;
		}
		if (one == name && where != nullptr)
			v->where = *where;
		if ((v->attrs & kValueAttributes) != 0) {
			if (!set_with_attributes(*v, one, text.view()) && one == name)
				return write_outcome::refused;
			continue;
		}
		const bool unchanged = in_environment(*v) && v->value == text.view();
		if (v->array_slot != 0)
			release_array(*v);
		v->value = text.view();
		v->exported = v->exported || _options.all_export;
		v->assigned = true;
		note_write(v->exported && !unchanged);
	}
	return write_outcome::written;
}

// A special tie's side made again after an unset.
[[gnu::noinline]] shell_state::write_outcome
shell_state::create_tied(std::string_view name, std::string_view value, const origin* where,
                         bool exported) {
	if (std::string_view partner; _special_ties && write_hooks::prompt_partner(name, partner))
		return write_prompt_pair(name, value, where, partner);
	tie_view t;
	if (!tie_for(name, nullptr, true, t))
		return write_outcome::plain;
	variable* const made = _vars.try_emplace(name, std::string_view{}, exported).first;
	if (where != nullptr)
		made->where = *where;
	return write_tied(*made, name, value, t) ? write_outcome::written : write_outcome::refused;
}

bool shell_state::tie_of(std::string_view name, tie_view& out) const {
	return tie_for(name, _vars.find(name), has_write_hook(name), out);
}

void shell_state::sync_array_from_scalar(const tie_view& t, std::string_view value) {
	variable* p = _vars.find(t.array);
	if (p == nullptr) {
		if (!t.special)
			return;
		p = _vars.try_emplace(t.array, std::string_view{}, false).first;
	} else if (!t.special && (p->attrs & attr_tied) == 0) {
		return;
	}
	note_write(in_environment(*p));
	if ((p->attrs & kValueAttributes) != 0) {
		const uint8_t keep = p->attrs & (attr_unique | attr_tied);
		clear_attributes(*p, t.array);
		p->attrs = keep;
	}
	array_storage& a = make_array(*p);
	split_at(value, t.separator, [&](std::string_view e) {
		a.bytes.append(e.data(), e.size());
		a.ends.push_back(static_cast<uint32_t>(a.bytes.size()));
	});
	p->assigned = true;
	note_repeats(*p);
}

void shell_state::sync_scalar_from_array(const tie_view& t, const variable& array) {
	variable* s = _vars.find(t.scalar);
	if (s == nullptr) {
		if (!t.special)
			return;
		s = _vars.try_emplace(t.scalar, std::string_view{}, _options.all_export).first;
	} else if (!t.special && (s->attrs & attr_tied) == 0) {
		return;
	}
	tl::string joined;
	if (array.array_slot != 0) {
		const array_view view = view_of(array);
		for (uint32_t i = 0; i < view.count; ++i) {
			if (i != 0)
				joined.push_back(t.separator);
			joined.append(view[i]);
		}
	}
	// What a write to PATH itself does: the command hash is forgotten.
	if (t.scalar == "PATH")
		_commands.clear();
	if ((s->attrs & kValueAttributes) != 0) {
		(void)set_with_attributes(*s, t.scalar, joined.view());
		return;
	}
	const bool unchanged = in_environment(*s) && s->value == joined.view();
	if (s->array_slot != 0)
		release_array(*s);
	s->value = joined.view();
	s->assigned = true;
	note_write(s->exported && !unchanged);
}

bool shell_state::write_tied(variable& v, std::string_view name, std::string_view value,
                             const tie_view& t) {
	if (name == t.array) {
		// `path=/x` is `path=(/x)`. Copied first: the value may view the
		// elements the write replaces.
		const tl::string one{value};
		note_write(in_environment(v));
		array_storage& a = make_array(v);
		a.bytes.append(one.data(), one.size());
		a.ends.push_back(static_cast<uint32_t>(a.bytes.size()));
		v.assigned = true;
		v.exported = v.exported || _options.all_export;
		sync_scalar_from_array(t, v);
		return true;
	}
	tl::string deduped;
	if ((v.attrs & attr_unique) != 0) [[unlikely]] {
		deduped = unique_joined(value, t.separator);
		value = deduped.view();
	}
	if ((v.attrs & kValueAttributes) != 0) {
		if (!set_with_attributes(v, name, value))
			return false;
	} else {
		const bool unchanged = in_environment(v) && v.value == value;
		if (v.array_slot != 0)
			release_array(v);
		v.value = value;
		v.exported = v.exported || _options.all_export;
		v.assigned = true;
		note_write(v.exported && !unchanged);
	}
	sync_array_from_scalar(t, v.value);
	return true;
}

void shell_state::after_array_write(std::string_view name, const variable& v) {
	if (_seeded_array != zsh_array::none) [[unlikely]]
		return take_zsh_array(name);
	if ((v.attrs & attr_tied) == 0 && !_special_ties)
		return;
	const bool hooked = has_write_hook(name);
	if (tie_view t; (hooked || (v.attrs & attr_tied) != 0) && tie_for(name, &v, hooked, t))
		sync_scalar_from_array(t, v);
}

shell_state::tie_refusal shell_state::tie(std::string_view scalar, std::string_view array,
                                          char separator) {
	if (scalar == array)
		return tie_refusal::itself;
	if (tie_view special; tie_for(scalar, nullptr, has_write_hook(scalar), special) ||
	                      tie_for(array, nullptr, has_write_hook(array), special)) {
		if (((display_flags(scalar) | display_flags(array)) & hidden) != 0)
			return tie_refusal::special;
		// The special pair is tied already, and stays as it is.
		return special.scalar != scalar || special.array != array ? tie_refusal::special
		       : special.separator != separator                   ? tie_refusal::separator
		                                                          : tie_refusal::none;
	}
	if (layer_depth() != 0) [[unlikely]]
		save_ties();
	variable* sv = _vars.find(scalar);
	variable* av = _vars.find(array);
	const bool scalar_tied = sv != nullptr && (sv->attrs & attr_tied) != 0;
	const bool array_tied = av != nullptr && (av->attrs & attr_tied) != 0;
	size_t same = _ties.size();
	for (size_t i = 0; i < _ties.size(); ++i) {
		const tie_entry& t = _ties[i];
		if (t.scalar.view() == scalar && t.array.view() == array)
			same = i;
		else if (scalar_tied && t.array.view() == scalar)
			return tie_refusal::array_tied;
		else if (scalar_tied && t.scalar.view() == scalar)
			return tie_refusal::scalar_tied;
	}
	if (same != _ties.size() && scalar_tied && array_tied) {
		if (_ties[same].separator != separator && (sv->readonly || av->readonly))
			return tie_refusal::readonly;
		if (_ties[same].separator != separator && sv->assigned) {
			// A new separator: zsh joins the array with it and splits that
			// again, so `typeset -T V v +` on `V=a+b` makes v `(a b)`.
			_ties[same].separator = separator;
			tl::string joined;
			if (parameter_value now; lookup_value(array, now) && now.is_array) {
				for (uint32_t i = 0; i < now.elements.count; ++i) {
					if (i != 0)
						joined.push_back(separator);
					joined.append(now.elements[i]);
				}
			}
			const tie_view t{_ties[same].scalar, _ties[same].array, separator, false};
			(void)write_tied(*sv, scalar, joined.view(), t);
		}
		_ties[same].separator = separator;
		return tie_refusal::none;
	}
	// An array tied to another scalar leaves it, and that scalar is unset.
	if (tie_view old; array_tied && tie_for(array, av, false, old) && old.array == array) {
		const tl::small_string was{old.scalar};
		av->attrs = static_cast<uint8_t>(av->attrs & ~attr_tied);
		if (const auto o = _vars.find(was); o != nullptr && (o->attrs & attr_tied) != 0) {
			o->attrs = static_cast<uint8_t>(o->attrs & ~attr_tied);
			(void)unset(was);
		}
	}
	if (same == _ties.size()) {
		// Entries that name either side belong to no binding any more.
		tl::erase_if(_ties, [&](const tie_entry& t) {
			return t.scalar.view() == scalar || t.array.view() == array ||
			       t.scalar.view() == array || t.array.view() == scalar;
		});
		tie_entry made;
		made.scalar.assign(scalar);
		made.array.assign(array);
		_ties.push_back(std::move(made));
		same = _ties.size() - 1;
	}
	_ties[same].separator = separator;
	// The scalar keeps a value it has; anything else is empty. An empty one it
	// was given is one empty element.
	sv = _vars.find(scalar);
	const bool given = sv != nullptr && sv->assigned && sv->array_slot == 0;
	if (sv == nullptr) {
		sv = _vars.try_emplace(scalar, std::string_view{}, _options.all_export).first;
	} else if (sv->array_slot != 0 || !sv->assigned) {
		note_write(in_environment(*sv));
		if (sv->array_slot != 0)
			release_array(*sv);
		sv->value.clear();
		sv->assigned = true;
	}
	sv->attrs = static_cast<uint8_t>(sv->attrs | attr_tied);
	av = _vars.find(array);
	if (av == nullptr)
		av = _vars.try_emplace(array, std::string_view{}, false).first;
	av->attrs = static_cast<uint8_t>(av->attrs | attr_tied);
	const tie_view t{_ties[same].scalar, _ties[same].array, separator, false};
	if (sv->value.empty() && !given) {
		note_write(in_environment(*av));
		if ((av->attrs & kValueAttributes) != 0) {
			const uint8_t keep = av->attrs & (attr_unique | attr_tied);
			clear_attributes(*av, array);
			av->attrs = keep;
		}
		(void)make_array(*av);
		av->assigned = true;
	} else {
		sync_array_from_scalar(t, sv->value);
	}
	return tie_refusal::none;
}

void shell_state::tie_specials() {
	_special_ties = true;
	for (const auto& p : write_hooks::kSpecialTies) {
		const variable* const sv = _vars.find(p.scalar);
		if (sv != nullptr && sv->assigned && sv->array_slot == 0)
			sync_array_from_scalar({p.scalar, p.array, ':', true}, sv->value);
		else if (const auto av = _vars.find(p.array); av != nullptr)
			erase_variable(av);
	}
}

void shell_state::untie_specials() noexcept {
	if (!_special_ties)
		return;
	_special_ties = false;
	if (const auto v = _vars.find("IFS"); v != nullptr && v->value.view() == kZshIfsDefault)
		v->value = kIfsDefault;
	for (const std::string_view name : {"NULLCMD", "READNULLCMD", "PROMPT", "PROMPT2", "PROMPT4"})
		if (const auto v = _vars.find(name); v != nullptr && !v->exported)
			erase_variable(v);
	// An inherited PROMPT is a plain variable there, and named no prompt.
	for (const auto& [posix, seeded] : {std::pair<std::string_view, std::string_view>{"PS1", "$ "},
	                                    {"PS2", "> "}, {"PS4", "+ "}}) {
		std::string_view zsh;
		(void)write_hooks::prompt_partner(posix, zsh);
		const auto p = _vars.find(posix);
		if (p == nullptr)
			continue;
		if (const auto v = _vars.find(zsh); v != nullptr && v->exported)
			p->value = seeded;
		else if (posix == "PS4" && p->value.view() == kZshPs4)
			p->value = seeded;
	}
	// The arrays tie_specials made: under sh, ksh and bash they are no names.
	for (const auto& p : write_hooks::kSpecialTies) {
		if (const auto av = _vars.find(p.array); av != nullptr && av->array_slot != 0) {
			release_array(*av);
			erase_variable(av);
			note_write(false);
		}
	}
}

uint8_t shell_state::attributes(std::string_view name) const noexcept {
	name = read_name(name);
	const auto it = _vars.find(name);
	return it == nullptr ? 0 : it->attrs;
}

uint8_t shell_state::display_flags(std::string_view name) const noexcept {
	const auto it = _vars.find(read_name(name));
	return it == nullptr ? 0 : it->display;
}

void shell_state::change_display_flags(std::string_view name, uint8_t on, uint8_t off) {
	if (variable* const v = _vars.find(read_name(name)); v != nullptr)
		v->display = static_cast<uint8_t>((v->display | on) & ~off & 7);
}

uint32_t shell_state::attribute_width(std::string_view name) const noexcept {
	name = read_name(name);
	const auto it = _attribute_extras.find(name);
	return it == nullptr ? 0 : it->width;
}

bool shell_state::assigned_text(std::string_view name, std::string_view& out) const {
	name = read_name(name);
	const auto it = _vars.find(name);
	if (it == nullptr || !it->assigned || it->array_slot != 0)
		return false;
	if ((it->attrs & kValueAttributes) != 0) {
		const auto extra = _attribute_extras.find(name);
		if (extra != nullptr && !extra->holds_real) {
			out = extra->raw;
			return true;
		}
	}
	out = it->value;
	return true;
}

bool shell_state::float_value(std::string_view name, double& out) const noexcept {
	if (numeric_kind(name) == 0)
		return false;
	const attribute_extra* const extra = _attribute_extras.find(read_name(name));
	if (extra == nullptr || !extra->holds_real)
		return false;
	out = extra->real();
	return true;
}

bool shell_state::change_attributes(std::string_view name, uint8_t on, uint8_t off,
                                    uint32_t width, bool replaced) {
	name = read_name(name);
	t_refusal = nullptr;
	// `x='f()'; integer x` runs shell code (#444): before anything below holds
	// on to the variable.
	if ((_recorded_mode & arith_calls) != 0 && (on & attr_integer) != 0 && !replaced) [[unlikely]] {
		std::string_view text;
		const auto was = _vars.find(name);
		// A numeric variable holds a number, which calls nothing.
		if (was != nullptr && was->assigned && was->array_slot == 0 && !was->readonly &&
		    (was->attrs & attr_integer) == 0 && lookup(name, text)) {
			arith_value number;
			if (!evaluate_number(text, number))
				return false;
			char digits[kArithmeticTextMax];
			if (!set(name, shown_value(number, digits, sizeof digits)))
				return false;
		}
	}
	const auto it = _vars.find(name);
	if (it == nullptr)
		return true;
	variable& v = *it;
	if (v.readonly && (on != 0 || off != 0))
		return false;
	if (v.array_slot != 0) {
		// An Array takes -U and nothing else; bash's takes -i, -l and -u for the
		// elements written from here on.
		const auto taken = static_cast<uint8_t>(
			_options.on(zsh_opt::opt::basharrays) ? attr_integer | attr_lower | attr_upper
			                                      : attr_unique);
		if ((on & taken & (attr_lower | attr_upper)) != 0)
			v.attrs &= static_cast<uint8_t>(~(attr_lower | attr_upper));
		v.attrs = static_cast<uint8_t>((v.attrs | (on & taken)) & ~(off & taken));
		// Said again it is done again: PATH may have brought `path` repeats.
		if ((on & taken & attr_unique) != 0 && !holds_hash(v)) {
			make_unique(v);
			after_array_write(name, v);
		}
		return true;
	}
	if ((on & attr_unique) != 0 && v.assigned && !v.value.empty()) [[unlikely]] {
		// -U on a tied scalar: its value is written again, deduplicated, and
		// the array with it.
		v.attrs = static_cast<uint8_t>(v.attrs | attr_unique);
		if (tie_view t; tie_for(name, &v, has_write_hook(name), t)) {
			std::string_view current = v.value;
			if (const auto extra = _attribute_extras.find(name);
			    extra != nullptr && (v.attrs & kValueAttributes) != 0)
				current = extra->raw;
			const tl::string held{current};
			if (!write_tied(v, name, held.view(), t))
				return false;
		}
	}
	// bash changes no value here: -i, -l and -u act on the writes that follow.
	if (_options.on(zsh_opt::opt::basharrays)) [[unlikely]] {
		uint8_t was = v.attrs;
		if ((on & (attr_lower | attr_upper)) != 0)
			was &= static_cast<uint8_t>(~(attr_lower | attr_upper));
		const auto now = static_cast<uint8_t>((was | on) & ~off);
		if (((v.attrs | now) & kValueAttributes) != 0)
			_attribute_extras[name].keep(v.value.view());
		if ((now & kValueAttributes) == 0)
			clear_attributes(v, name);
		v.attrs = now;
		return true;
	}
	// A tied scalar whose value the change rewrote rewrites its array (#367).
	const auto follow = [&] {
		const bool hooked = has_write_hook(name);
		if (tie_view t; (hooked || (v.attrs & attr_tied) != 0) && tie_for(name, &v, hooked, t))
			sync_array_from_scalar(t, v.value);
	};
	auto now = static_cast<uint8_t>((v.attrs | on) & ~off);
	attribute_extra* const had = (v.attrs & kValueAttributes) != 0 ? _attribute_extras.find(name) : nullptr;
	// zsh makes a variable whose type changes - a scalar, an integer, a float -
	// anew: it has the attributes the change named and no others, and a number
	// made a scalar is the text its form gives, `16#FF` or `1.23` (#494).
	const attribute_extra before = had != nullptr ? *had : attribute_extra{};
	const attribute_extra* const form = (now & attr_integer) != 0 ? _attribute_extras.find(name) : nullptr;
	const auto type_of = [](bool numeric, bool real) { return !numeric ? 0 : real ? 2 : 1; };
	const bool retyped = v.assigned &&
	                     type_of((v.attrs & attr_integer) != 0, had != nullptr && had->holds_real) !=
	                         type_of((now & attr_integer) != 0, form != nullptr && form->numeric_kind != 0);
	if (retyped) {
		now &= static_cast<uint8_t>(on | attr_integer | ~kValueAttributes);
		if (had != nullptr) {
			had->width = 0;
			if ((now & attr_integer) == 0) {
				had->keep(plain_form(*had).view());
				had->numeric_kind = 0;
				had->precision = had->base = 0;
			}
		}
	}
	if ((now & kValueAttributes) == 0) {
		// The last value attribute gone: the value is the text as assigned again.
		const bool rewritten = (v.attrs & kValueAttributes) != 0;
		if (rewritten) {
			if (had != nullptr) {
				if (v.assigned)
					v.value = std::move(had->raw);
				_attribute_extras.erase(had);
			}
			note_write(in_environment(v));
		}
		v.attrs = now;
		if (rewritten && v.assigned)
			follow();
		return true;
	}
	tl::small_string raw;
	if ((v.attrs & kValueAttributes) != 0) {
		if (had != nullptr)
			raw = had->number_text();
	} else {
		raw = v.value;
	}
	if (replaced && retyped && (now & attr_integer) != 0)
		raw.clear();
	const uint8_t was = v.attrs;
	attribute_extra& extra = _attribute_extras[name];
	if (width != 0)
		extra.width = width;
	v.attrs = now;
	if (!v.assigned) {
		extra.keep(raw.view());
		return true;
	}
	// A number that stays one only shows itself again.
	if (!retyped && (was & attr_integer) != 0) {
		if (extra.holds_real)
			show_float(v, extra);
		else
			show(v, extra, extra.raw.view());
		follow();
		return true;
	}
	// Re-derived as if assigned again, which also evaluates an integer.
	if (!set_with_attributes(v, name, raw)) {
		v.attrs = was;
		if ((was & kValueAttributes) == 0) {
			_attribute_extras.erase(name);
		} else {
			extra = before;
		}
		return false;
	}
	follow();
	return true;
}

bool shell_state::append_scalar(std::string_view name, std::string_view value) {
	editor_console::variable edited{};
	const bool of_editor = _editor_console != nullptr && editor_console::variable_named(name, edited);
	if (!of_editor) {
		const auto it = _vars.find(name);
		if (it != nullptr && it->assigned && (it->attrs & kValueAttributes) != 0) [[unlikely]] {
			name = read_name(name);
			const auto extra = _attribute_extras.find(name);
			const tl::small_string number = extra != nullptr ? extra->number_text() : it->value;
			std::string_view was = number;
			if (it->array_slot != 0 && !lookup(name, was))
				was = (it->attrs & attr_integer) != 0 ? "0" : "";
			// zsh: `+=` on a number adds, and nothing is zero.
			if ((it->attrs & attr_integer) != 0 &&
			    value.find_first_not_of(" \t\n") == std::string_view::npos)
				value = "0";
			tl::string joined;
			if ((it->attrs & attr_integer) != 0) {
				joined.push_back('(');
				joined.append(was);
				joined.append(")+(");
				joined.append(value);
				joined.push_back(')');
			} else {
				joined.append(was);
				joined.append(value);
			}
			return set(name, joined);
		}
		// A variable with nothing on it grows in place, or a string built by
		// `x+=` in a loop is copied whole at every turn (#334).
		if (it != nullptr && it->assigned && !it->readonly && !it->exported && it->array_slot == 0 &&
		    (it->attrs & kSlowWriteAttributes) == 0 && _vars.unwatched() && !_options.all_export &&
		    !has_write_hook(name)) [[likely]] {
			t_refusal = nullptr;
			// In small steps too: a value reaches any size by them.
			if (const size_t n = it->value.size() + value.size();
			    n >= tl::memory_limit::kCounted && !takes_large(&it->value, n)) [[unlikely]]
				return false;
			it->value.append(value);
			note_write(false);
			return true;
		}
	}
	std::string_view previous;
	if (lookup(name, previous)) {
		// A copy, because the write replaces the bytes `previous` views.
		tl::string joined{previous};
		// `CURSOR+=1` adds: it is an integer.
		if (of_editor && edited == editor_console::variable::cursor)
			joined.push_back('+');
		joined.append(value);
		return set(name, joined);
	}
	return set(name, value);
}

void shell_state::run_rebinding_hooks(std::string_view name, const std::string_view* value) noexcept {
	if (name == "OPTIND")
		_getopts_offset = 0, ++_optind_writes;
	else if (name == "PATH")
		_commands.clear();
	else if (name == "FUNCNEST")
		note_function_nest(value);
	else if (name == "GLOBIGNORE")
		note_globignore(value);
	else if (name == "BASH_XTRACEFD")
		note_trace_fd(value, false);
	else {
		note_history_setting(name, value);
		note_editor_setting(name);
	}
}

bool shell_state::make_local(std::string_view name, bool hide) {
	const bool made = make_local_one(name);
	if (hide) [[unlikely]] {
		_vars.find(name)->display |= hidden;
		return made;
	}
	// A special tie's two sides are local together, and tied (#367): zsh's
	// `local PATH` is a PATH and a path of this call's. The new pair is the
	// declared side's empty value: `local PATH` makes path `('')`, `local path`
	// makes PATH empty.
	if (!made || !has_write_hook(name)) [[likely]]
		return made;
	if (std::string_view partner; _special_ties && write_hooks::prompt_partner(name, partner)) {
		(void)make_local_one(partner);
		return made;
	}
	tie_view t;
	if (!tie_for(name, nullptr, true, t))
		return made;
	const bool scalar = name == t.scalar;
	(void)make_local_one(scalar ? t.array : t.scalar);
	if (scalar) {
		sync_array_from_scalar(t, {});
	} else if (variable* const v = _vars.find(name); v != nullptr) {
		(void)make_array(*v);
		v->assigned = true;
		sync_scalar_from_array(t, *v);
	}
	return made;
}

// Where `name` was last seen among the call's records, plus one; 0 for a name
// that is not there.
[[gnu::noinline]] uint32_t shell_state::indexed_local(std::string_view name, uint32_t mark) {
	const auto count = static_cast<uint32_t>(_shadowed.size());
	const auto bucket_of = [this](uint64_t hash) {
		size_t b = hash & (_local_index.size() - 1);
		while (_local_index[b] != 0 && (_local_index[b] ^ hash) >> 32 != 0)
			b = (b + 1) & (_local_index.size() - 1);
		return b;
	};
	if (_indexed_mark != mark || _indexed_through < mark) {
		_indexed_mark = mark;
		_indexed_through = mark;
	}
	if (_indexed_through == mark ||
	    (size_t{_local_index_used} + (count - _indexed_through)) * 2 > _local_index.size()) {
		// Room for as many again before the next time.
		size_t size = 64;
		while (size < size_t{count - mark} * 4)
			size *= 2;
		_local_index.clear();
		_local_index.resize(size);
		_local_index_used = 0;
		_indexed_through = mark;
	}
	for (; _indexed_through < count; ++_indexed_through) {
		const shadowed& record = _shadowed[_indexed_through];
		if (record.layer)
			continue;
		const uint64_t hash = tl::hash_bytes(name_of(record));
		uint64_t& bucket = _local_index[bucket_of(hash)];
		_local_index_used += bucket == 0;
		bucket = (hash & 0xffffffff00000000u) | (_indexed_through + 1);
	}
	return static_cast<uint32_t>(_local_index[bucket_of(tl::hash_bytes(name))]);
}

// The record of this call's `local` of `name`, or SIZE_MAX.
[[gnu::always_inline]] inline size_t shell_state::local_of_call(std::string_view name) {
	const uint32_t mark = _scope_marks.back();
	size_t i = _shadowed.size();
	// Every record is read while there are few; for the 10,000th `local` that was
	// 10,000 names.
	if (constexpr size_t kFew = 32; i - mark > kFew) [[unlikely]] {
		const uint32_t found = indexed_local(name, mark);
		if (found == 0)
			return SIZE_MAX;
		if (found <= i && !_shadowed[found - 1].layer && name_of(_shadowed[found - 1]) == name)
			return found - 1;
	}
	// Newest first: a prefix hides a local of the same call (#469).
	while (i-- > mark)
		if (!_shadowed[i].layer && name_of(_shadowed[i]) == name)
			return i;
	return SIZE_MAX;
}

bool shell_state::make_local_one(std::string_view name) {
	const auto it = _vars.find_own(name);
	const auto fresh = [&] {
		_vars.try_emplace(name, std::string_view{}, false);
		note_write(false);
		const std::string_view empty;
		run_rebinding_hooks(name, &empty);
	};
	if (_scope_marks.empty()) {
		if (it != nullptr)
			return false;
		fresh();
		return true;
	}
	if (const size_t i = local_of_call(name); i != SIZE_MAX) {
		_shadowed[i].temporary = false;
		// Local to this call already. Unset since, it is set and empty again.
		if (it != nullptr)
			return false;
		fresh();
		return true;
	}
	hide_binding(name, it);
	return true;
}

bool shell_state::inherit_hidden(std::string_view name) {
	const size_t at = innermost(name);
	variable* const mine = _vars.find_own(name);
	if (at == SIZE_MAX || mine == nullptr || !_shadowed[at].existed)
		return false;
	const shadowed& outer = _shadowed[at];
	const bool refers = is_nameref(outer.saved);
	mine->value = outer.saved.value;
	mine->exported = outer.saved.exported;
	mine->readonly = outer.saved.readonly;
	mine->assigned = outer.saved.assigned || refers;
	mine->attrs = refers ? 0 : static_cast<uint8_t>(outer.saved.attrs & ~attr_tied);
	if (outer.saved.array_slot != 0) {
		// Its elements may move when the new array is made.
		const uint32_t from = outer.saved.array_slot;
		(void)make_array(*mine);
		copy_array(_arrays[from - 1], storage_of(*mine));
		note_repeats(*mine);
	}
	if (outer.had_extra)
		_attribute_extras.insert_or_assign(name, attribute_extra{outer.extra});
	note_write(in_environment(*mine));
	std::string_view value;
	if (lookup(name, value))
		run_rebinding_hooks(name, &value);
	return mine->assigned;
}

// The binding `it` of `name`, or none, goes on the undo list and an empty one
// takes its place.
void shell_state::hide_binding(std::string_view name, variable* it) {
	shadowed record;
	record.name_at = static_cast<uint32_t>(_shadowed_names.size());
	record.name_size = static_cast<uint32_t>(name.size());
	_shadowed_names.append(name.data(), name.size());
	// The index does not know this one, nor any that take the places after it.
	if (_indexed_through > _shadowed.size())
		_indexed_through = static_cast<uint32_t>(_shadowed.size());
	const std::string_view empty;
	if (it == nullptr) {
		_shadowed.push_back(std::move(record));
		_vars.try_emplace(name, std::string_view{}, false);
		note_write(false);
		run_rebinding_hooks(name, &empty);
		return;
	}
	record.existed = true;
	const bool was_in_environment = in_environment(*it);
	if ((it->attrs & kValueAttributes) != 0) {
		const auto extra = _attribute_extras.find(name);
		if (extra != nullptr) {
			record.extra = std::move(*extra);
			record.had_extra = true;
			_attribute_extras.erase(extra);
		}
	}
	// The hidden binding MOVES: its string and its Array slot go with it, and
	// nothing is copied.
	record.saved = std::move(*it);
	*it = variable{std::string_view{}, false};
	_shadowed.push_back(std::move(record));
	note_write(was_in_environment);
	run_rebinding_hooks(name, &empty);
}

size_t shell_state::innermost(std::string_view name) const noexcept {
	for (size_t r = _shadowed.size(); r-- > 0;)
		if (!_shadowed[r].layer && _shadowed[r].is_private <= kPrivate &&
		    name_of(_shadowed[r]) == name)
			return r;
	return SIZE_MAX;
}

bool shell_state::make_temporary(std::string_view name, std::string_view value) {
	variable* const it = _vars.find_own(name);
	if (it != nullptr && it->readonly)
		return false;
	// `v=1 v=2 f` is one binding.
	bool mine = false;
	for (size_t r = _shadowed.size();
	     r-- > 0 && (_shadowed[r].layer || _shadowed[r].prefix == _prefix_level) && !mine;)
		mine = !_shadowed[r].layer && name_of(_shadowed[r]) == name;
	if (!mine) {
		hide_binding(name, it);
		_shadowed.back().temporary = true;
		_shadowed.back().prefix = _prefix_level;
	}
	const bool ok = set(name, value);
	mark_exported(name);
	return ok;
}

void shell_state::take_away(size_t record) noexcept {
	tl::vector<tl::small_string> retied;
	put_back(_shadowed[record], retied);
	_shadowed[record].name_size = 0;
	_shadowed[record].existed = false;
	if (!retied.empty()) [[unlikely]]
		resync_retied(retied);
}

void shell_state::end_prefix(bool keep_locals) noexcept {
	const uint32_t level = _prefix_level--;
	for (size_t r = _shadowed.size(); r-- > 0;) {
		if (keep_locals && _shadowed[r].prefix == level && !_shadowed[r].temporary &&
		    !_scope_marks.empty()) {
			_shadowed[r].prefix = 0;
			continue;
		}
		const shadowed& record = _shadowed[r];
		if (record.prefix == level && record.name_size != 0)
			take_away(r);
		// Off the list when nothing above it needs its place.
		if (_shadowed[r].prefix == level && r + 1 == _shadowed.size()) {
			_shadowed_names.resize(_shadowed[r].name_at);
			_shadowed.pop_back();
		} else if (_shadowed[r].prefix != 0 && _shadowed[r].prefix < level) {
			break;
		}
		if (!_scope_marks.empty() && r <= _scope_marks.back())
			break;
	}
}

void shell_state::keep_temporary(std::string_view name) {
	if (_declaring_prefix == 0 || _declaring_prefix != _prefix_level)
		return;
	const size_t r = innermost(name);
	std::string_view now;
	if (r == SIZE_MAX || !_shadowed[r].temporary || _shadowed[r].prefix != _prefix_level ||
	    !lookup(name, now))
		return;
	const tl::small_string value{now};
	take_away(r);
	if (set(name, value.view()))
		mark_exported(name);
}

void shell_state::scope_takes_prefix() noexcept {
	uint32_t& mark = _scope_marks.back();
	while (mark > 0 && _shadowed[mark - 1].prefix == _prefix_level)
		--mark;
}

bool shell_state::is_temporary(std::string_view name) const noexcept {
	if (_prefix_level == 0)
		return false;
	const size_t r = innermost(name);
	// Though a `local` of its call took it over.
	return r != SIZE_MAX && _shadowed[r].prefix != 0;
}

bool shell_state::bound_outside_layer(std::string_view name) const noexcept {
	if (_layers.empty())
		return false;
	const size_t r = innermost(name);
	return r != SIZE_MAX && r < _layers.back().undo_mark;
}

bool shell_state::unset_binding(std::string_view name) {
	const size_t r = _shadowed.empty() ? SIZE_MAX : innermost(name);
	if (r == SIZE_MAX || (!_shadowed[r].temporary && r >= _scope_marks.back()))
		return unset(name);
	if (is_readonly(name))
		return false;
	take_away(r);
	return true;
}

bool shell_state::leave_function_scope(bool restore_options) noexcept {
	const auto level = static_cast<uint32_t>(_scope_marks.size());
	const bool restored = _restore_through >= level;
	if (restored) [[unlikely]]
		restore_call(level, restore_options);
	uint32_t mark = _scope_marks.back();
	_scope_marks.pop_back();
	// A layer open around this call saved globals the call wrote (#331): they
	// go below its `local`s, and stay.
	if (_vars.layers() != 0) [[unlikely]] {
		for (size_t i = mark; i < _shadowed.size(); ++i) {
			if (_shadowed[i].layer) {
				set_aside_layer_records(mark);
				break;
			}
		}
		while (mark < _shadowed.size() && _shadowed[mark].layer)
			++mark;
	}
	// The user-tied bindings this return put back (#367). One whose partner
	// stayed visible through the call may have missed a write to it.
	tl::vector<tl::small_string> retied;
	const bool privates = _privates != 0;
	if (privates) [[unlikely]]
		for (size_t i = mark; i < _shadowed.size(); ++i)
			_privates -= _shadowed[i].is_private != 0;
	while (_shadowed.size() > mark) {
		shadowed& record = _shadowed.back();
		if (record.name_size != 0) [[likely]]
			put_back(record, retied);
		_shadowed_names.resize(record.name_at);
		_shadowed.pop_back();
	}
	if (!retied.empty()) [[unlikely]]
		resync_retied(retied);
	if (privates) [[unlikely]]
		bring_privates_back(level);
	return restored;
}

void shell_state::mark_private(std::string_view name) {
	const size_t i = _scope_marks.empty() ? SIZE_MAX : local_of_call(name);
	if (i == SIZE_MAX)
		return;
	_shadowed[i].is_private = kPrivate;
	++_privates;
	if (variable* const v = _vars.find(name); v != nullptr)
		v->display |= is_private;
}

// The binding of `record`'s name and the one the record holds change places.
void shell_state::change_places(shadowed& record, tl::vector<tl::small_string>& retied) {
	const std::string_view name = name_of(record);
	variable_table::table& vars = _vars.raw();
	variable now;
	attribute_extra extra;
	bool had_extra = false;
	auto it = vars.find(name);
	const bool existed = it != nullptr;
	bool environment_changed = existed && in_environment(*it);
	if (existed) {
		if (attribute_extra* const e = _attribute_extras.find(name); e != nullptr) {
			extra = std::move(*e);
			had_extra = true;
			_attribute_extras.erase(e);
		}
		now = std::move(*it);
	}
	const tl::small_string* value = nullptr;
	if (record.existed) {
		if (!existed)
			it = vars.try_emplace(name).first;
		*it = std::move(record.saved);
		if (record.had_extra)
			_attribute_extras.insert_or_assign(name, std::move(record.extra));
		environment_changed = environment_changed || in_environment(*it);
		if (it->assigned && it->array_slot == 0)
			value = &it->value;
		if ((it->attrs & attr_tied) != 0)
			retied.emplace_back(name);
	} else if (existed) {
		_ifs_entry = nullptr;
		vars.erase(it);
	}
	record.existed = existed;
	record.saved = std::move(now);
	record.had_extra = had_extra;
	record.extra = std::move(extra);
	const std::string_view text = value != nullptr ? value->view() : std::string_view{};
	run_rebinding_hooks(name, value != nullptr ? &text : nullptr);
	note_write(environment_changed);
}

void shell_state::set_privates_aside() {
	if (_privates == _privates_aside)
		return;
	tl::vector<tl::small_string> retied;
	_aside_for = kPrivate + scope_level();
	for (size_t i = _shadowed.size(); _privates != _privates_aside && i-- > 0;) {
		if (_shadowed[i].is_private != kPrivate)
			continue;
		change_places(_shadowed[i], retied);
		_shadowed[i].is_private = _aside_for;
		++_privates_aside;
	}
	resync_retied(retied);
}

void shell_state::bring_privates_back(uint32_t level) {
	if (_aside_for != kPrivate + level)
		return;
	tl::vector<tl::small_string> retied;
	const uint32_t mine = std::exchange(_aside_for, 0);
	for (size_t i = _shadowed.size(); _privates_aside != 0 && i-- > 0;) {
		if (_shadowed[i].is_private <= kPrivate)
			continue;
		if (_shadowed[i].is_private != mine) {
			_aside_for = _shadowed[i].is_private;
			break;
		}
		change_places(_shadowed[i], retied);
		_shadowed[i].is_private = kPrivate;
		--_privates_aside;
	}
	resync_retied(retied);
}

// Inlined: a return pops one record per `local`, and this is that pop.
[[gnu::always_inline]] inline void shell_state::put_back(shadowed& record,
                                                        tl::vector<tl::small_string>& retied) noexcept {
	// Read before the record is popped and its bytes are dropped; nothing
	// below pushes onto the stack, so the view holds. The raw table: a record
	// a layer saves is never written back through the funnel, and a call's
	// `local` was saved by the layer when it was made.
	const std::string_view name = name_of(record);
	variable_table::table& vars = _vars.raw();
	bool environment_changed = false;
	auto it = vars.find(name);
	if (it != nullptr) {
		environment_changed = in_environment(*it);
		if (it->array_slot != 0)
			release_array(*it);
		if (it->attrs != 0)
			clear_attributes(*it, name);
		if (!record.existed) {
			_ifs_entry = nullptr;
			vars.erase(it);
			it = nullptr;
		}
	}
	// A layer's copy restores an extra the binding had whatever its bits,
	// since `typeset -F` sets the form before the attribute (#331).
	if (record.layer) [[unlikely]] {
		if (attribute_extra* const extra = _attribute_extras.find(name); extra != nullptr)
			_attribute_extras.erase(extra);
		restamp(_layer_stamps, name, record.prior_stamp);
	}
	const tl::small_string* restored = nullptr;
	if (record.existed) {
		if (it == nullptr)
			it = vars.try_emplace(name).first;
		const uint32_t copy = record.layer ? std::exchange(record.saved.array_slot, 0) : 0;
		*it = std::move(record.saved);
		if (copy != 0) [[unlikely]] {
			make_array(*it) = std::move(_layer_arrays[copy - 1]);
			note_repeats(*it);
		}
		if (record.had_extra)
			_attribute_extras.insert_or_assign(name, std::move(record.extra));
		environment_changed = environment_changed || in_environment(*it);
		if (it->assigned && it->array_slot == 0)
			restored = &it->value;
		if ((it->attrs & attr_tied) != 0) [[unlikely]]
			retied.emplace_back(name);
	}
	std::string_view value;
	if (restored != nullptr)
		value = *restored;
	run_rebinding_hooks(name, restored != nullptr ? &value : nullptr);
	note_write(environment_changed);
}

void shell_state::set_aside_layer_records(uint32_t mark) {
	// Layer records first, `local`s after, each in its order; the names are
	// rebuilt to match. Cold: only a call's FIRST write of a global inside a
	// layer leaves one here.
	tl::vector<shadowed> layered;
	tl::vector<shadowed> locals;
	tl::vector<char> layered_names;
	tl::vector<char> local_names;
	const uint32_t names_at = _shadowed[mark].name_at;
	for (size_t i = mark; i < _shadowed.size(); ++i) {
		shadowed& record = _shadowed[i];
		const std::string_view name = name_of(record);
		tl::vector<char>& names = record.layer ? layered_names : local_names;
		record.name_at = static_cast<uint32_t>(names.size());
		names.append(name.data(), name.size());
		(record.layer ? layered : locals).push_back(std::move(record));
	}
	_shadowed.resize(mark);
	_shadowed_names.resize(names_at);
	_indexed_through = 0;
	for (tl::vector<shadowed>* group : {&layered, &locals}) {
		const tl::vector<char>& names = group == &layered ? layered_names : local_names;
		const auto base = static_cast<uint32_t>(_shadowed_names.size());
		_shadowed_names.append(names.data(), names.size());
		for (shadowed& record : *group) {
			record.name_at += base;
			_shadowed.push_back(std::move(record));
		}
	}
}

void shell_state::resync_retied(const tl::vector<tl::small_string>& retied) noexcept {
	for (const tl::small_string& name : retied) {
		const auto it = _vars.find(name);
		tie_view t;
		if (it == nullptr || !tie_for(name, it, false, t))
			continue;
		const std::string_view other = name.view() == t.scalar ? t.array : t.scalar;
		bool both = false;
		for (const tl::small_string& one : retied)
			both = both || one.view() == other;
		const auto partner = _vars.find(other);
		if (both || partner == nullptr || (partner->attrs & attr_tied) == 0)
			continue;
		if (other == t.scalar)
			sync_array_from_scalar(t, partner->value);
		else
			sync_scalar_from_array(t, *partner);
	}
}

tl::vector<std::string_view> shell_state::local_names() const {
	tl::vector<std::string_view> names;
	for (size_t i = _scope_marks.empty() ? _shadowed.size() : _scope_marks.back();
	     i < _shadowed.size(); ++i)
		if (!_shadowed[i].layer && !_shadowed[i].temporary && _shadowed[i].name_size != 0)
			names.push_back(name_of(_shadowed[i]));
	std::sort(names.begin(), names.end());
	return names;
}

uint32_t shell_state::binding_level(std::string_view name) const noexcept {
	for (size_t r = _shadowed.size(); r-- > 0;) {
		if (_shadowed[r].layer || _shadowed[r].is_private > kPrivate || name_of(_shadowed[r]) != name)
			continue;
		return static_cast<uint32_t>(
			std::upper_bound(_scope_marks.begin(), _scope_marks.end(), static_cast<uint32_t>(r)) -
			_scope_marks.begin());
	}
	return 0;
}

// --- the layer (#331 phase 2) -------------------------------------------------

bool shell_state::enter_layer() {
	if (_layers.size() >= kMaxLayerDepth)
		return false;
	note_context_change();
	// Read before the reset below, and only when some trap has an action or
	// the interactive defaults hold: the common case pays the any_handler scan
	// it already paid.
	const bool handlers = _signals.any_handler();
	uint64_t subshell_signals = 0;
	if (!_layers.empty())
		subshell_signals = _layers.back().subshell_signals;
	else if (handlers || _signals.interactive_defaults())
		subshell_signals = _signals.reset_by_subshell();
	layer_frame& f = _layers.emplace_back();
	f.subshell_signals = subshell_signals;
	f.undo_mark = static_cast<uint32_t>(_shadowed.size());
	f.scope_depth = static_cast<uint32_t>(_scope_marks.size());
	f.array_mark = static_cast<uint32_t>(_layer_arrays.size());
	f.function_mark = static_cast<uint32_t>(_layer_functions.size());
	f.alias_mark = static_cast<uint32_t>(_layer_aliases.size());
	f.packs_on = _packs_on;
	f.packs_hidden = static_cast<uint16_t>(_packs_hidden.size());
	f.positional_depth = _positional.depth();
	f.options = option_state_now();
	monitor_is_the_shells();
	f.sticky = _sticky;
	f.getopts_offset = _getopts_offset;
	f.optind_writes = _optind_writes;
	f.computed = _computed;
	f.optind_one = _optind_one;
	f.trap_entry_status = _trap_entry_status;
	f.tty_fd = _tty_fd;
	f.in_subshell = _in_subshell;
	f.forms_process_groups = _forms_process_groups;
	f.captured_output = _captured_output;
	f.coprocess = _coprocess;
	_vars.set_layers(static_cast<uint32_t>(_layers.size()));
	_signals.set_table_only(true);
	// What enter_subshell does to the state, as table state: see the header.
	// The trap table is copied only when the reset changes it.
	if (handlers) {
		save_traps();
		_signals.reset_handlers_in_table();
	}
	_trap_entry_status.reset();
	_in_subshell = true;
	_tty_fd = -1;
	return true;
}

shell_state::layer_exit shell_state::leave_layer() noexcept {
	LESH_ASSERT(!_layers.empty());
	note_context_change();
	layer_frame& f = _layers.back();
	// Calls still open inside the layer end first, so their `local`s are put
	// back before the layer's copies of what they hid. The executor returns
	// through every call before it leaves a layer; this is the backstop.
	LESH_ASSERT(_scope_marks.size() == f.scope_depth);
	while (_scope_marks.size() > f.scope_depth)
		(void)leave_function_scope();
	while (_positional.depth() > f.positional_depth)
		_positional.pop();
	// Nothing below is a write the layer saves: its own restore least of all.
	_vars.set_layers(0);

	// Newest first, and not only the layer's copies: a `local` the body made
	// at the level of a call the layer opened inside (`f() { (local x) }`)
	// is the layer's too, and its record sits above the mark, after the copy
	// the same declaration saved.
	tl::vector<tl::small_string> retied;
	while (_shadowed.size() > f.undo_mark) {
		shadowed& record = _shadowed.back();
		if (record.name_size != 0) [[likely]]
			put_back(record, retied);
		_shadowed_names.resize(record.name_at);
		_shadowed.pop_back();
	}
	if (!retied.empty()) [[unlikely]]
		resync_retied(retied);
	_layer_arrays.resize(f.array_mark);
	_ifs_entry = nullptr;

	while (_layer_functions.size() > f.function_mark) {
		saved_function& saved = _layer_functions.back();
		const std::string_view name = saved.name.view();
		function_definition* const now = _functions.find(name);
		if (saved.existed) {
			if (now != nullptr) {
				drop_function(*now);
				*now = std::move(saved.definition);
			} else {
				(void)_functions.try_emplace(name, std::move(saved.definition));
			}
			_hook_functions |= hook_bit(name);
		} else if (now != nullptr) {
			drop_function(*now);
			_functions.erase(now);
			_hook_functions &= static_cast<std::uint8_t>(~hook_bit(name));
		}
		restamp(_layer_function_stamps, name, saved.prior_stamp);
		_layer_functions.pop_back();
	}
	_function_listing.fresh = false;

	while (_layer_aliases.size() > f.alias_mark) {
		saved_alias& saved = _layer_aliases.back();
		const std::string_view name = saved.name.view();
		if (saved.existed) {
			set_alias(name, saved.text.view());
			set_alias_global(name, saved.global);
			_aliases.find(name)->where = saved.where;
		} else {
			(void)erase_alias(name);
		}
		restamp(_layer_alias_stamps, name, saved.prior_stamp);
		_layer_aliases.pop_back();
	}
	while (_packs_hidden.size() > f.packs_hidden)
		_packs_hidden.pop_back();
	if (_packs_on != f.packs_on) [[unlikely]]
		set_packs(f.packs_on);

	if (f.ties_saved)
		_ties = std::move(f.ties);
	if (f.zsh_tables_saved) {
		drop_zsh_tables(_zsh_tables);
		_zsh_tables = std::exchange(f.zsh, nullptr);
		refresh_recorded_mode();
	}
	// After the variables: PATH's restore empties the table its hook runs on.
	if (f.commands_saved)
		_commands.restore(f.commands);
	if (f.positional_saved) {
		const std::string_view all = f.positional.view();
		_positional.replace(f.positional_ends.size(), [&](size_t i) {
			const uint32_t begin = i == 0 ? 0 : f.positional_ends[i - 1];
			return all.substr(begin, f.positional_ends[i] - begin);
		});
	}
	if (f.dir_stack_saved)
		_dir_stack = std::move(f.dir_stack);
	put_option_state(f.options);
	_sticky = f.sticky;
	if (f.traps.taken())
		_signals.restore(f.traps);
	// The variables' hooks moved these; the values at the mark are the truth.
	_getopts_offset = f.getopts_offset;
	_optind_writes = f.optind_writes;
	_computed = f.computed;
	_optind_one = f.optind_one;
	_trap_entry_status = f.trap_entry_status;
	_tty_fd = f.tty_fd;
	_in_subshell = f.in_subshell;
	_forms_process_groups = f.forms_process_groups;
	_captured_output = f.captured_output;
	// A coprocess started inside ends with the layer, as it would with a child.
	if (_coprocess.read != f.coprocess.read && _coprocess.read >= 0)
		::close(_coprocess.read);
	if (_coprocess.write != f.coprocess.write && _coprocess.write >= 0)
		::close(_coprocess.write);
	_coprocess = f.coprocess;
	if (f.umask >= 0)
		(void)::umask(static_cast<mode_t>(f.umask));
	layer_exit result = layer_exit::restored;
	if (f.cwd_fd >= 0) {
		if (!lazy_fchdir(f.cwd_fd))
			result = layer_exit::cwd_lost;
		::close(f.cwd_fd);
		_working_directory = std::move(f.working_directory);
	}
	_layers.pop_back();
	_vars.set_layers(static_cast<uint32_t>(_layers.size()));
	_signals.set_table_only(!_layers.empty());
	_signals.sync_exit_signals();
	return result;
}

shell_state::unscoped shell_state::layer_must_fork() const noexcept {
	return _layers.empty() ? unscoped::none : _layers.back().must_fork;
}

bool shell_state::leave_layer_for(unscoped why) {
	if (_hook_runner != nullptr && _hook_runner->fork_out_of_layer(why))
		return true;
	// The child of the fork has no layer left; a layer nobody can fork out of
	// keeps the reason.
	if (!_layers.empty())
		mark_unscoped(why);
	return false;
}

bool shell_state::leaves_for_pid(std::string_view text) const {
	return layer_depth() != 0 && _hook_runner != nullptr &&
	       text.find(_pid_in_table ? "sysparams" : "BASHPID") != std::string_view::npos &&
	       _hook_runner->fork_out_of_layer(unscoped::process);
}

void shell_state::forget_layers() noexcept {
	if (_layers.empty())
		return;
	note_context_change();
	_subshell_forks += static_cast<uint32_t>(_layers.size());
	// The layers' copies leave the undo list; the `local`s stay, in order, and
	// each call's mark moves down past the copies that were below it.
	if (!_shadowed.empty()) {
		tl::vector<shadowed> kept;
		tl::vector<char> names;
		uint32_t count = 0;
		size_t mark = 0;
		for (size_t i = 0;; ++i) {
			while (mark < _scope_marks.size() && _scope_marks[mark] <= i)
				_scope_marks[mark++] = count;
			if (i == _shadowed.size())
				break;
			shadowed& record = _shadowed[i];
			if (record.layer) {
				// Its Array copy is in _layer_arrays, dropped below.
				record.saved.array_slot = 0;
				continue;
			}
			const std::string_view name = name_of(record);
			record.name_at = static_cast<uint32_t>(names.size());
			names.append(name.data(), name.size());
			kept.push_back(std::move(record));
			++count;
		}
		_shadowed = std::move(kept);
		_indexed_through = 0;
		_shadowed_names = std::move(names);
	}
	_layer_arrays.clear();
	_layer_functions.clear();
	_layer_aliases.clear();
	_layer_stamps.clear();
	_layer_function_stamps.clear();
	_layer_alias_stamps.clear();
	// The table the kernel still matches: the outermost one a layer saved. A
	// layer saves on its first trap change, so no layer outside it changed one.
	signal_state::saved_table before;
	for (layer_frame& f : _layers) {
		drop_zsh_tables(f.zsh);
		if (f.cwd_fd >= 0)
			::close(f.cwd_fd);
		if (!before.taken() && f.traps.taken())
			before = std::move(f.traps);
	}
	_layers.clear();
	_vars.set_layers(0);
	_signals.set_table_only(false);
	_signals.adopt_table_in_child(&before);
}

void shell_state::become_layer_child() noexcept {
	forget_layers();
	note_context_change();
	// enter_subshell's other facts; its trap reset the layer made already.
	_cooperation = &noop_cooperation();
	_in_subshell = true;
	tl::memory_limit::forked();
	if (_parent_fd_count != 0)
		close_parent_fds();
}

void shell_state::mark_unscoped(unscoped why) noexcept {
	layer_frame& f = _layers.back();
	if (f.must_fork == unscoped::none)
		f.must_fork = why;
}

void shell_state::restamp(tl::name_table<uint32_t>& stamps, std::string_view name,
                          uint32_t prior) noexcept {
	uint32_t* const stamp = stamps.find(name);
	if (stamp == nullptr)
		return;
	if (prior == 0)
		stamps.erase(stamp);
	else
		*stamp = prior;
}

void shell_state::copy_array(const array_storage& from, array_storage& to) {
	to.bytes = from.bytes;
	to.ends = from.ends;
	if (from.extra == nullptr)
		return;
	if (const index_storage* const gaps = from.gaps(); gaps != nullptr) {
		auto* const copy = new index_storage;
		copy->at = gaps->at;
		to.extra = copy;
		return;
	}
	// Live entries in insertion order, which is the order a hash iterates.
	const hash_storage& source = *from.hash();
	auto* const copy = new hash_storage;
	for (size_t i = 0; i < source.map.slots(); ++i) {
		const tl::insertion_map::entry& e = source.map.at(i);
		if (e.live)
			copy->map.try_emplace(e.key.view()).first->assign(e.value.view());
	}
	copy->key_total = source.key_total;
	copy->value_total = source.value_total;
	copy->declared_only = source.declared_only;
	to.extra = copy;
}

void shell_state::save_binding(std::string_view name) {
	// A name viewed out of the undo list's own bytes would dangle when this
	// pushes onto it; nothing passes one (put_back writes through the raw table).
	LESH_ASSERT(name.data() < _shadowed_names.data() ||
	            name.data() >= _shadowed_names.data() + _shadowed_names.size());
	const auto depth = static_cast<uint32_t>(_layers.size());
	uint32_t* const stamp = _layer_stamps.find(name);
	if (stamp != nullptr && *stamp == depth)
		return;
	// PATH's restore empties the command hash, and a PATH written here rebinds
	// it: the parent's table, `hash -p` entries and all, comes back whole.
	if (name == "PATH" || name == "path") [[unlikely]]
		save_command_hash();
	shadowed record;
	record.layer = true;
	record.prior_stamp = stamp != nullptr ? *stamp : 0;
	record.name_at = static_cast<uint32_t>(_shadowed_names.size());
	record.name_size = static_cast<uint32_t>(name.size());
	if (const variable* const v = std::as_const(_vars).find(name); v != nullptr) {
		record.existed = true;
		record.saved.value = v->value;
		record.saved.exported = v->exported;
		record.saved.readonly = v->readonly;
		record.saved.assigned = v->assigned;
		record.saved.attrs = v->attrs;
		record.saved.where = v->where;
		if (v->array_slot != 0) {
			copy_array(storage_of(*v), _layer_arrays.emplace_back());
			record.saved.array_slot = static_cast<uint32_t>(_layer_arrays.size());
		}
	}
	if (const attribute_extra* const extra = _attribute_extras.find(name); extra != nullptr) {
		record.extra = *extra;
		record.had_extra = true;
	}
	_shadowed_names.append(name.data(), name.size());
	_shadowed.push_back(std::move(record));
	if (stamp != nullptr)
		*stamp = depth;
	else
		(void)_layer_stamps.try_emplace(name, depth);
}

void shell_state::save_function(std::string_view name) {
	const auto depth = static_cast<uint32_t>(_layers.size());
	uint32_t* const stamp = _layer_function_stamps.find(name);
	if (stamp != nullptr && *stamp == depth)
		return;
	saved_function& saved = _layer_functions.emplace_back();
	saved.name.assign(name);
	saved.prior_stamp = stamp != nullptr ? *stamp : 0;
	if (const function_definition* const now = _functions.find(name); now != nullptr) {
		saved.existed = true;
		saved.definition = *now;
	}
	if (stamp != nullptr)
		*stamp = depth;
	else
		(void)_layer_function_stamps.try_emplace(name, depth);
}

void shell_state::save_alias(std::string_view name) {
	const auto depth = static_cast<uint32_t>(_layers.size());
	uint32_t* const stamp = _layer_alias_stamps.find(name);
	if (stamp != nullptr && *stamp == depth)
		return;
	saved_alias& saved = _layer_aliases.emplace_back();
	saved.name.assign(name);
	saved.prior_stamp = stamp != nullptr ? *stamp : 0;
	if (const alias_entry* const now = _aliases.find(name); now != nullptr) {
		saved.existed = true;
		saved.global = now->global;
		saved.where = now->where;
		saved.text.assign(now->value());
	}
	if (stamp != nullptr)
		*stamp = depth;
	else
		(void)_layer_alias_stamps.try_emplace(name, depth);
}

void shell_state::save_umask() {
	layer_frame& f = _layers.back();
	if (f.umask >= 0)
		return;
	const mode_t mask = ::umask(0);
	(void)::umask(mask);
	f.umask = static_cast<int>(mask);
}

bool shell_state::save_cwd() {
	// LAZILY, at the first `cd` and not on entry: ksh93u+m measured opening `.`
	// for every subshell as the cost (NEWS L1341). One try per layer: a
	// directory that cannot be opened is a fork trigger, not a retry.
	layer_frame& f = _layers.back();
	if (f.cwd_tried)
		return false;
	f.cwd_tried = true;
#ifdef O_SEARCH
	constexpr int kFlags = O_SEARCH | O_DIRECTORY | O_CLOEXEC;
#else
	constexpr int kFlags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#endif
	int fd = ::open(".", kFlags);
#ifdef O_SEARCH
	if (fd < 0)
		fd = ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
	if (fd < 0)
		return leave_layer_for(unscoped::cwd);
	// Above the descriptors shell code names, as every saved fd is.
	f.cwd_fd = lesh::move_high(fd);
	f.working_directory.assign(_working_directory.view());
	return false;
}

void shell_state::save_command_hash() {
	layer_frame& f = _layers.back();
	if (f.commands_saved)
		return;
	f.commands_saved = true;
	_commands.save(f.commands);
}

[[gnu::cold]] bool shell_state::assign_positional(std::string_view name,
                                                  std::string_view value, bool append) {
	if (name == "0") {
		// Kept for good, as the names of the files a shell reads are: a function's
		// own `0=x` ends with it, and the caller's view must still be there.
		tl::string text;
		if (append)
			text.assign(script_name_value());
		text.append(value);
		_argzero = text.empty() ? std::string_view{""} : origin_file(make_origin(text, 0));
		return true;
	}
	const numeric_result parsed = parse_integer(name, numeric_site::positional_parameter_index);
	if (parsed.status != numeric_parse::ok || parsed.value < 1 || parsed.value > 1000000)
		return false;
	const auto index = static_cast<size_t>(parsed.value);
	const size_t count = positional_count();
	tl::vector<tl::string> held;
	held.reserve(index > count ? index : count);
	for (size_t i = 1; i <= count; ++i) {
		std::string_view arg;
		(void)positional_at(i, arg);
		held.emplace_back(arg);
	}
	while (held.size() < index)
		held.emplace_back();
	if (append)
		held[index - 1].append(value);
	else
		held[index - 1] = tl::string{value};
	tl::vector<std::string_view> views;
	views.reserve(held.size());
	for (const tl::string& s : held)
		views.push_back(s.view());
	set_positional(std::span<const std::string_view>{views.data(), views.size()});
	return true;
}

void shell_state::save_positional() {
	layer_frame& f = _layers.back();
	// A call's frame is the call's: it is popped before the layer ends.
	if (f.positional_saved || _positional.depth() != f.positional_depth)
		return;
	f.positional_saved = true;
	for (size_t i = 0; i < _positional.size(); ++i) {
		std::string_view arg;
		(void)positional_at(i + 1, arg);
		f.positional.append(arg);
		f.positional_ends.push_back(static_cast<uint32_t>(f.positional.size()));
	}
}

void shell_state::save_directory_stack() {
	layer_frame& f = _layers.back();
	if (f.dir_stack_saved)
		return;
	f.dir_stack_saved = true;
	f.dir_stack = _dir_stack;
}

void shell_state::save_ties() {
	layer_frame& f = _layers.back();
	if (f.ties_saved)
		return;
	f.ties_saved = true;
	f.ties = _ties;
}

void shell_state::save_traps() {
	layer_frame& f = _layers.back();
	if (!f.traps.taken())
		_signals.save(f.traps);
}

void shell_state::hide_trap(int condition, signal_state::hidden_trap& out) {
	if (layer_depth() != 0) [[unlikely]]
		save_traps();
	_signals.hide_trap(condition, out);
}

void shell_state::unhide_trap(int condition, signal_state::hidden_trap& in) {
	if (layer_depth() != 0) [[unlikely]]
		save_traps();
	_signals.unhide_trap(condition, in);
}

// --- LOCAL_OPTIONS, LOCAL_TRAPS and emulation (#286) ------------------------

namespace {

// Where each option row lives (#329): one of lesh's own `set -o` fields, by
// the row's name or by `no` and its name turned the other way (`clobber` is
// `noclobber`); else a bit of `options::flags` when lesh reads the row; else
// a recorded bit. Built at compile time from the tables, so neither repeats
// the other and no lookup pays for a guard.
struct option_home {
	bool shell_state::options::*field = nullptr;
	bool inverted = false;
	int8_t flag = -1;
};

constexpr std::array<option_home, zsh_opt::kRowCount> kHomes = [] {
	std::array<option_home, zsh_opt::kRowCount> out{};
	for (size_t i = 0; i < zsh_opt::kRowCount; ++i) {
		const std::string_view name = zsh_opt::at(i).name;
		for (const auto& row : kOptionTable) {
			if (row.name.empty())
				continue;
			if (row.name == name)
				out[i] = {row.field, false, -1};
			else if (row.name.size() == name.size() + 2 && row.name.starts_with("no") &&
			         row.name.substr(2) == name)
				out[i] = {row.field, true, -1};
		}
		for (size_t f = 0; f < zsh_opt::kOptNames.size(); ++f)
			if (zsh_opt::kOptNames[f] == name)
				out[i].flag = static_cast<int8_t>(f);
	}
	return out;
}();
static_assert(std::none_of(kHomes.begin(), kHomes.end(), [](const option_home& h) {
	return h.field != nullptr && h.flag >= 0;
}));

} // namespace

bool shell_state::zsh_option_is_lesh(size_t row) noexcept {
	return kHomes[row].field != nullptr;
}

[[gnu::cold]] bool zsh_opt::bang_is_special() noexcept {
	static constexpr auto banghist = static_cast<size_t>(row("banghist"));
	return g_diagnostic_state != nullptr && g_diagnostic_state->interactive() &&
	       g_diagnostic_state->zsh_option_on(banghist) &&
	       g_diagnostic_state->history_marks().bang == '!';
}

shell_state::history_characters shell_state::history_marks() const noexcept {
	history_characters out;
	if (const variable* const set = _vars.find("histchars"); set != nullptr && set->assigned) [[unlikely]] {
		const std::string_view text = set->value.view();
		out.bang = !text.empty() ? text[0] : '\0';
		out.hat = text.size() > 1 ? text[1] : '\0';
	}
	return out;
}

bool shell_state::zsh_option_on(size_t row) const noexcept {
	const option_home& home = kHomes[row];
	if (home.field != nullptr)
		return (_options.*home.field) != home.inverted;
	if (home.flag >= 0)
		return (_options.flags >> home.flag & 1U) != 0;
	return recorded_option_flipped(row) != zsh_opt::at(row).on_by_default();
}

static constexpr auto kMagicEqual = static_cast<size_t>(zsh_opt::row("magicequalsubst"));

void shell_state::set_zsh_option(size_t row, bool on) noexcept {
	const option_home& home = kHomes[row];
	if (home.field != nullptr) {
		note_option_write();
		write_option(_options, home.field, on != home.inverted);
		return;
	}
	if (home.flag >= 0) {
		note_option_write();
		_options.set(static_cast<zsh_opt::opt>(home.flag), on);
		return;
	}
	set_recorded_option_flipped(row, on != zsh_opt::at(row).on_by_default());
	if (row == kMagicEqual) {
		note_option_write();
		note_zsh_glob();
	}
}

// Keeps kMagicEqualNote.
void shell_state::note_zsh_glob() noexcept {
	if (_emulation.shell == emulation::bash)
		return;
	_options.flags = recorded_option_flipped(kMagicEqual) || zsh_opt::patterns_off != 0
	                     ? _options.flags | zsh_opt::kMagicEqualNote
	                     : _options.flags & ~zsh_opt::kMagicEqualNote;
}

void shell_state::set_patterns_off(uint16_t off) noexcept {
	if (off == zsh_opt::patterns_off)
		return;
	note_option_write();
	zsh_opt::patterns_off = off;
	note_zsh_glob();
}

// zsh's installemulation: every row the emulation covers takes its value in
// that emulation, the OPT_EMULATE rows for `emulate X`, every settable one for
// `emulate -R X`. lesh's own rows (zsh_opt::kLeshTable) are rows like any
// other, and so are its two presets. Switching INTO lesh's bash preset also
// writes `banghist` and `bashrematch` though neither is OPT_EMULATE (#346):
// the preset is lesh's, not zsh's bash = sh. `banghist` at a prompt only, as
// bash's histexpand (#469).
static signal_state::exit_signals exit_signals_of(emulation shell) noexcept {
	return shell == emulation::bash ? signal_state::exit_signals::all
	       : shell == emulation::sh ? signal_state::exit_signals::none
	                                : signal_state::exit_signals::hangup;
}

void shell_state::install_emulation(emulation_mode mode) {
	_signals.set_entry_ignores_stay(mode.shell == emulation::sh || mode.shell == emulation::bash);
	note_option_write();
	note_context_change();
	static constexpr auto banghist = static_cast<size_t>(zsh_opt::row("banghist"));
	static constexpr auto bashrematch = static_cast<size_t>(zsh_opt::row("bashrematch"));
	for (size_t row = 0; row < zsh_opt::kRowCount; ++row) {
		const zsh_option& o = zsh_opt::at(row);
		const bool bash_pair = mode.shell == emulation::bash && (row == banghist || row == bashrematch);
		if (bash_pair || o.emulated(mode.fully))
			set_zsh_option(row, o.on_in(mode.shell) &&
			                        !(bash_pair && row == banghist && !_interactive));
	}
	// bash's expand_aliases is on at a prompt and off in a script (#469).
	if (mode.shell == emulation::bash && _interactive)
		_options.set(zsh_opt::opt::aliases, true);
	_options.shopts = 0;
	_options.flags &= ~zsh_opt::kBashGlobNote;
	_emulation = mode;
	zsh_opt::patterns_off = 0;
	note_zsh_glob();
	_records_history = mode.shell == emulation::bash && _interactive;
	_status_style = statuses_style_of(mode.shell);
	_records_mask = records_mask_of(_status_style);
	_signals.set_debug_style(mode.shell == emulation::bash);
	_signals.set_exit_signals(exit_signals_of(mode.shell));
	note_trace_options();
	if (mode.shell == emulation::bash) {
		std::string_view ignore;
		if (lookup("GLOBIGNORE", ignore) && !ignore.empty())
			note_globignore(&ignore);
	}
	note_base_options();
}

void shell_state::note_bash_glob(std::string_view ignore) noexcept {
	if (!ignore.empty() || (_options.shopts & (shopt::kGlobStar | shopt::kShowDots)) != 0)
		_options.flags |= zsh_opt::kBashGlobNote;
	else
		_options.flags &= ~zsh_opt::kBashGlobNote;
}

void shell_state::note_globignore(const std::string_view* value) noexcept {
	if (_emulation.shell != emulation::bash)
		return;
	note_option_write();
	if (value == nullptr)
		_options.set(zsh_opt::opt::globdots, false);
	else if (!value->empty())
		_options.set(zsh_opt::opt::globdots, true);
	note_bash_glob(value != nullptr ? *value : std::string_view{});
}

parameter_source::bash_glob shell_state::bash_glob_settings() const {
	bash_glob out{.star = (_options.shopts & shopt::kGlobStar) != 0,
	              .dot_dirs = (_options.shopts & shopt::kShowDots) != 0,
	              .ignore = {}};
	(void)lookup("GLOBIGNORE", out.ignore);
	return out;
}

bool shell_state::shopt_on(size_t row) const noexcept {
	const shopt::descriptor& d = shopt::kTable[row];
	if (d.what == shopt::kind::option)
		return zsh_option_on(static_cast<size_t>(zsh_opt::row(d.option))) != d.inverted;
	return ((_options.shopts >> row & 1U) != 0) != d.on_by_default;
}

void shell_state::set_shopt(size_t row, bool on) noexcept {
	const shopt::descriptor& d = shopt::kTable[row];
	if (d.what == shopt::kind::option) {
		set_zsh_option(static_cast<size_t>(zsh_opt::row(d.option)), on != d.inverted);
		return;
	}
	note_option_write();
	const uint64_t bit = uint64_t{1} << row;
	_options.shopts = on == d.on_by_default ? _options.shopts & ~bit : _options.shopts | bit;
	note_bash_glob(bash_glob_settings().ignore);
}

// bash's `$BASH_COMMAND`: the command on one line, as bash prints it - the
// head of a compound one, no trailing blank but `case`'s.
void bash_command_text(tl::string& out, const syntax::tree& t, syntax::node_index n) {
	syntax::deparse_command(out, t, n);
	if (t[n].kind == syntax::node_kind::subshell) {
		// `( a; b )`, where the listing has a line for each.
		tl::string line;
		std::string_view rest = out.view();
		while (!rest.empty()) {
			const size_t eol = rest.find('\n');
			std::string_view one = rest.substr(0, eol);
			rest.remove_prefix(eol == std::string_view::npos ? rest.size() : eol + 1);
			while (!one.empty() && (one.front() == ' ' || one.front() == '\t'))
				one.remove_prefix(1);
			if (!line.empty())
				line.append(line.view() == "(" || one == ")" ? " " : "; ");
			line.append(one);
		}
		out = std::move(line);
		return;
	}
	if (const size_t eol = out.view().find('\n'); eol != std::string_view::npos)
		out.resize(eol);
	while (!out.empty() && (out.back() == ' ' || out.back() == '\t'))
		out.pop_back();
	if (t[n].kind == syntax::node_kind::case_clause)
		out.push_back(' ');
}

void shell_state::set_shopt_bit(uint64_t bit, bool on) noexcept {
	note_option_write();
	_options.shopts = on ? _options.shopts | bit : _options.shopts & ~bit;
	note_trace_options();
}

void shell_state::note_trace_options() noexcept {
	uint8_t kept = 0;
	if ((_options.shopts & shopt::kErrTrace) != 0)
		kept |= signal_state::kCallErr;
	if ((_options.shopts & shopt::kFuncTrace) != 0)
		kept |= signal_state::kCallDebug | signal_state::kCallReturn;
	if ((_options.shopts & shopt::kExtDebug) != 0)
		kept |= signal_state::kCallArguments;
	_signals.set_inherited_call_traps(kept);
}

void shell_state::running_command(tl::string& out) const {
	if (_origin == nullptr)
		return;
	const syntax::tree& t = *_origin;
	for (size_t i = 0; i < t.node_count(); ++i) {
		const auto n = static_cast<syntax::node_index>(i);
		switch (t[n].kind) {
			case syntax::node_kind::simple_command:
			case syntax::node_kind::case_clause:
			case syntax::node_kind::conditional:
			case syntax::node_kind::arith_command:
			case syntax::node_kind::subshell:
				if (t.span_of(t[n]).offset == _origin_offset) {
					bash_command_text(out, t, n);
					return;
				}
				break;
			default: break;
		}
	}
}

uint32_t shell_state::intern_sticky(sticky_emulation sticky) {
	for (size_t i = 0; i < _stickies.size(); ++i)
		if (_stickies[i] == sticky)
			return static_cast<uint32_t>(i + 1);
	_stickies.push_back(std::move(sticky));
	return static_cast<uint32_t>(_stickies.size());
}

void shell_state::install_sticky(uint32_t id) {
	const sticky_emulation& sticky = _stickies[id - 1];
	install_emulation(sticky.mode);
	for (const auto& [row, on] : sticky.options)
		set_zsh_option(row, on);
	_sticky = id;
}

void shell_state::save_options_for_calls() {
	const auto level = static_cast<uint32_t>(_scope_marks.size());
	_option_snapshots.push_back({option_state_now(), _options_saved_through + 1, level});
	_options_saved_through = level;
	_restore_through = std::max(_restore_through, level);
}

void shell_state::put_option_state(const option_state& saved) noexcept {
	_options = saved.opts;
	_recorded_options = saved.recorded;
	zsh_opt::patterns_off = saved.patterns_off;
	if (_emulation.shell != saved.mode.shell) {
		_status_style = statuses_style_of(saved.mode.shell);
		_records_mask = records_mask_of(_status_style);
		_signals.set_debug_style(saved.mode.shell == emulation::bash);
		_signals.set_exit_signals(exit_signals_of(saved.mode.shell));
	}
	_emulation = saved.mode;
	note_trace_options();
	refresh_recorded_mode();
	note_base_options();
}

void shell_state::localize_set_options() {
	const auto level = static_cast<uint32_t>(_scope_marks.size());
	if (!_local_options.empty() && _local_options.back().level == level)
		return;
	_local_options.push_back({level, bash_set_options(*this)});
	_restore_through = std::max(_restore_through, level);
}

// Leaving call `level`. zsh's doshfunc: the options come back when the call
// returns with LOCAL_OPTIONS on (the value at the return is the one that
// counts) or when it ran under a sticky emulation it installed; the traps it
// saved under LOCAL_TRAPS come back either way.
void shell_state::restore_call(uint32_t level, bool restore_options) noexcept {
	if (!_local_options.empty() && _local_options.back().level == level) [[unlikely]] {
		restore_bash_set_options(*this, _local_options.back().on);
		_local_options.pop_back();
	}
	if (_options_saved_through == level) {
		option_snapshot& top = _option_snapshots.back();
		// The pattern characters `disable -p` turned off have a rule of their own.
		const uint16_t off = _options.on(zsh_opt::opt::localpatterns) ? top.state.patterns_off
		                                                              : zsh_opt::patterns_off;
		if (restore_options || _options.on(zsh_opt::opt::localoptions))
			put_option_state(top.state);
		if (off != zsh_opt::patterns_off) [[unlikely]] {
			zsh_opt::patterns_off = off;
			note_zsh_glob();
		}
		// Still the entry state of every shallower call it covers.
		if (top.highest == top.lowest)
			_option_snapshots.pop_back();
		else
			--top.highest;
		_options_saved_through = _option_snapshots.empty() ? 0 : _option_snapshots.back().highest;
	}
	// zsh's endtrapscope: an EXIT trap this call set goes with it, to run once
	// the traps the call changed are back.
	if (_signals.exit_level() == level && _signals.disposition_of(kExitTrap) == disposition::handler) {
		_taken_exit.function = _signals.is_function_trap(kExitTrap);
		_taken_exit.command.assign(_signals.trap_command(kExitTrap));
		_taken_exit.definition = {};
		if (_taken_exit.function) {
			if (const function_definition* def = lookup_function("TRAPEXIT"))
				_taken_exit.definition = *def;
			erase_trap_function(kExitTrap);
		}
		if (layer_depth() != 0) [[unlikely]]
			save_traps();
		_signals.reset(kExitTrap);
		_exit_taken = true;
	}
	while (!_saved_traps.empty() && _saved_traps.back().level == level) {
		put_saved_trap(_saved_traps.back());
		_saved_traps.pop_back();
	}
	const uint32_t traps = _saved_traps.empty() ? 0 : _saved_traps.back().level;
	_restore_through = std::max({_options_saved_through, traps,
	                             _local_options.empty() ? 0 : _local_options.back().level});
}

// zsh's dosavetrap rule: under LOCAL_TRAPS for any condition, and for EXIT
// whenever POSIX_TRAPS is off - a native EXIT trap set in a function is that
// call's, localtraps or not.
bool shell_state::note_trap_change(int signo) {
	// A layer keeps the table it was entered with; a trap on a real signal is
	// one it cannot keep to itself (#331): the disposition is the process's.
	// The lazy fork comes first: its child has no layer left to save into.
	if (layer_depth() != 0) [[unlikely]] {
		if (signo > 0 && signo < kMaxSignal && leave_layer_for(unscoped::signal_trap))
			return true;
		if (layer_depth() != 0)
			save_traps();
	}
	const auto level = static_cast<uint32_t>(_scope_marks.size());
	if (level == 0)
		return false;
	const bool saves = signo == kExitTrap ? !_options.on(zsh_opt::opt::posixtraps)
	                                      : _options.on(zsh_opt::opt::localtraps);
	if (!saves)
		return false;
	for (size_t i = _saved_traps.size(); i-- > 0 && _saved_traps[i].level == level;)
		if (_saved_traps[i].signo == signo)
			return false;
	saved_trap t{level, signo, _signals.disposition_of(signo),
	             tl::string{_signals.trap_command(signo)}, 0, false, {}};
	if (signo == kExitTrap)
		t.exit_level = _signals.exit_level();
	if (_signals.is_function_trap(signo)) {
		t.function = true;
		if (const function_definition* def = lookup_function(trap_function_name(signo).view()))
			t.definition = *def;
	}
	_saved_traps.push_back(std::move(t));
	_restore_through = std::max(_restore_through, level);
	return false;
}

void shell_state::put_saved_trap(saved_trap& t) {
	if (layer_depth() != 0) [[unlikely]]
		save_traps();
	if (_signals.is_function_trap(t.signo))
		erase_trap_function(t.signo);
	if (t.function && t.definition.owner != nullptr) {
		const tl::string name = trap_function_name(t.signo);
		note_function_write(name.view());
		_function_listing.fresh = false;
		const auto [entry, made] = _functions.try_emplace(name.view(), t.definition);
		if (!made) {
			drop_function(*entry);
			*entry = t.definition;
		}
		_signals.set_function_trap(t.signo);
		if (t.signo == SIGCHLD)
			note_sigchld_trap();
	} else {
		switch (t.how) {
		case disposition::handler:
			_signals.set_trap(t.signo, t.command);
			if (t.signo == SIGCHLD)
				note_sigchld_trap();
			break;
		case disposition::ignore:
			_signals.set_ignore(t.signo);
			break;
		case disposition::default_action:
			_signals.reset(t.signo);
			break;
		}
	}
	if (t.signo == kExitTrap)
		_signals.set_exit_level(t.exit_level);
}

bool shell_state::change_trap(int signo, trap_change what, std::string_view command) {
	if (note_trap_change(signo))
		return true;
	if (_signals.is_function_trap(signo))
		erase_trap_function(signo);
	switch (what) {
	case trap_change::reset:
		_signals.reset(signo);
		return false;
	case trap_change::ignore:
		_signals.set_ignore(signo);
		return false;
	case trap_change::command:
		_signals.set_trap(signo, command);
		if (signo == SIGCHLD)
			note_sigchld_trap();
		break;
	}
	if (signo == kExitTrap && !_options.on(zsh_opt::opt::posixtraps))
		_signals.set_exit_level(scope_level());
	return false;
}

int shell_state::trap_function_condition(std::string_view name) noexcept {
	if (name.size() <= 4 || name.substr(0, 4) != "TRAP")
		return -1;
	const std::string_view condition = name.substr(4);
	// A number or a SIG prefix names nothing here: TRAPINT, not TRAP2.
	if ((condition[0] >= '0' && condition[0] <= '9') || condition.starts_with("SIG"))
		return -1;
	return signal_state::trap_condition_number(condition);
}

tl::string shell_state::trap_function_name(int signo) const {
	tl::string name{"TRAP"};
	if (signo == kZerrTrap)
		name.append("ZERR");
	else
		name.append(_signals.trap_condition_name(signo));
	return name;
}

void shell_state::erase_trap_function(int signo) noexcept {
	const tl::string name = trap_function_name(signo);
	if (function_definition* found = _functions.find(name.view())) {
		if (layer_depth() != 0) [[unlikely]] {
			save_function(name.view());
			found = _functions.find(name.view());
		}
		_function_listing.fresh = false;
		drop_function(*found);
		_functions.erase(found);
	}
}

bool shell_state::take_function_exit_trap(taken_exit_trap& out) noexcept {
	if (!_exit_taken)
		return false;
	_exit_taken = false;
	out.function = _taken_exit.function;
	out.command = std::move(_taken_exit.command);
	out.definition = std::move(_taken_exit.definition);
	return true;
}

} // namespace lesh::runtime
