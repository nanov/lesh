#pragma once

// LESH'S OWN SCRIPTS WITHOUT AN `execve` OF LESH (#330, part 1).
//
// When lesh runs `./script` and the program the kernel would start is this
// same lesh - a file with no shebang, which POSIX 2.9.1.1 runs as a shell
// script and lesh used to run by re-executing itself, or a shebang that names
// lesh (`#!/path/to/lesh`, `#!/usr/bin/env lesh`) - the forked child does not
// exec. It puts the PROCESS back to what `execve` would have left (the fds
// marked close-on-exec closed, caught signals defaulted, the globals a fresh
// image starts with), and then runs main's own startup on the argv the kernel
// would have built. A script is a new shell, not a subshell: nothing of the
// parent's `shell_state` is reset, because none of it is used - the child
// builds a fresh one from the environment the exec would have passed, and
// abandons the parent's heap without freeing it.
//
// EXACT OR NOT AT ALL. Anything the classification below cannot reproduce
// byte for byte - a shebang line it does not parse the kernel's way, an
// interpreter that is not this image, an invocation main would refuse, one
// that would be interactive - answers false, and the caller execs as it always
// did. `LESH_SCRIPT=exec`, read once at startup, turns the whole path off.
//
// The runtime cannot start a shell - main's startup, the leshnici builtins and
// the consoles live above it - so main lends the two entry points through
// `shell_state::set_fresh_shell`. A state with none (every unit test that
// builds its own) execs, as before.

#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <sys/types.h>

namespace lesh::runtime {

class shell_state;

// A script's text without its NUL bytes: dash and bash step over them (#471).
void drop_nul_bytes(tl::string& script);

// The two entry points main lends the executor.
struct fresh_shell {
	// Whether a lesh started with `argv` would run non-interactively, with an
	// invocation it accepts. False sends the caller to `execve`, which then
	// reports whatever main would have.
	bool (*accepts)(char** argv);
	// Becomes that lesh: `reset_process_for_fresh_image`, `environ = envp`, the
	// startup with `own_path` as the executable path the new image would have
	// reported, and `_exit` with its status. Never returns (a pointer cannot
	// carry `[[noreturn]]`).
	void (*run)(char** argv, char** envp, const char* own_path);
};

// Which file this process's image was loaded from, taken once at startup so a
// binary replaced on disk since (a rebuild) is not mistaken for the running one.
struct image_identity {
	dev_t dev = 0;
	ino_t ino = 0;
	bool known = false;
};

[[nodiscard]] image_identity identity_of(std::string_view path) noexcept;

// The argv - and the executable path - a fresh lesh would be started with.
// `argv` points into `bytes` and into the caller's own argument strings.
struct fresh_invocation {
	tl::string bytes;
	tl::string own_path;
	tl::vector<char*> argv;
};

enum class script_kind : unsigned char {
	other,    // not a lesh script: exec it
	lesh,     // `out` is filled
	missing,  // open said ENOENT, ENOTDIR, ELOOP or ENAMETOOLONG - errno is
	          // what execve would have said, so the search need not ask it
};

// `file` is about to be exec'd with `args` and `envp`. `lesh`, with `out`
// filled, when the kernel would start THIS lesh for it through a shebang - by
// path, or through `/usr/bin/env lesh` and the PATH in `envp`.
//
// Three calls for a binary (open, read, close), which is why `script_verdicts`
// remembers the answer and the common command never asks twice.
[[nodiscard]] script_kind lesh_shebang(const char* file, char* const* args, char* const* envp,
                                       const image_identity& self, fresh_invocation& out);

// WHICH PATHNAMES ARE NOT LESH SCRIPTS, remembered so an external command pays
// for the question once per shell rather than once per run (#330). Only the
// NEGATIVE answer is kept, and it is kept without a stat to validate it: if
// the file changes into a lesh script, the stale answer sends it to execve -
// the path every script took before #330 - so a wrong entry costs speed and
// never correctness. A positive answer is never kept; a lesh script is peeked
// every time, which is three calls beside a run that saves an exec.
//
// Direct-mapped, 64 slots, keyed by the pathname's hash and checked against
// the pathname itself. The shell fills it before it forks (`plan_exec`, and
// the spawn lane's own search), so a forked child reads its copy and adds no
// call to the exec.
class script_verdicts {
public:
	[[nodiscard]] bool known_other(std::string_view path) const noexcept {
		const std::uint64_t key = hash(path);
		const slot& s = _slots[key % kSlots];
		return s.used && s.key == key && s.path.view() == path;
	}
	void note_other(std::string_view path) {
		const std::uint64_t key = hash(path);
		slot& s = _slots[key % kSlots];
		s.key = key;
		s.path.assign(path);
		s.used = true;
	}

private:
	static constexpr std::size_t kSlots = 64;
	struct slot {
		std::uint64_t key = 0;
		tl::string path;
		bool used = false;
	};
	// FNV-1a: a pathname is short, and this runs once per command.
	[[nodiscard]] static std::uint64_t hash(std::string_view path) noexcept {
		std::uint64_t h = 14695981039346656037ull;
		for (const char c : path) {
			h ^= static_cast<unsigned char>(c);
			h *= 1099511628211ull;
		}
		return h;
	}
	slot _slots[kSlots];
};

// `file` was refused with ENOEXEC: what re-executing `self` on it would have
// started. False when `self` is no longer the image this process runs.
[[nodiscard]] bool no_shebang(std::string_view self, const image_identity& identity,
                              const char* file, char* const* args, fresh_invocation& out);

// The runtime's half of what `execve` resets, for `fresh_shell::run` to call:
// every caught signal back to SIG_DFL (an ignore stays, as across exec), the
// pending-trap flags clear, every fd marked close-on-exec closed, the stdio
// buffers empty and their flags clear. The caller resets the layers above the
// runtime first.
//
// NOT RESET, because nothing in the binary changes it: the alternate signal
// stack and the C locale (neither `sigaltstack` nor `setlocale` is imported -
// tools/dynamic_surface.py lists what is). NOT RESETTABLE without `setvbuf`,
// which is not imported either: whether stdout is line- or fully buffered was
// decided by the parent's first write, so a script's builtins may cut their
// output into different `write`s than an exec'd one would. The bytes and their
// order are the same - every builtin's output is flushed before the next
// command runs.
void reset_process_for_fresh_image() noexcept;

} // namespace lesh::runtime
