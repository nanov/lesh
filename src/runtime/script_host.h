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

#include <string_view>
#include <sys/types.h>

namespace lesh::runtime {

class shell_state;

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

// `file` is about to be exec'd with `args` and `envp`. True, with `out`
// filled, when the kernel would start THIS lesh for it through a shebang - by
// path, or through `/usr/bin/env lesh` and the PATH in `envp`.
[[nodiscard]] bool lesh_shebang(const char* file, char* const* args, char* const* envp,
                                const image_identity& self, fresh_invocation& out);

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
