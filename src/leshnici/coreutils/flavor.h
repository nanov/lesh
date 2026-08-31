#pragma once

#include <cstdint>

// THE `-G` FLAVOUR (#181's owner decision, 2026-08-27; the constant lands with
// #222 because the quoting default needed it first). One letter, two meanings:
// GNU coreutils' `-G` drops the group column and BSD's turns colour on, and no
// runtime flag can make one binary mean both without inventing behaviour
// neither system has. So the flavour is a COMPILE-TIME constant, every use of
// it is a `constexpr`/template parameter, and the test binary instantiates BOTH
// sides - which is what keeps the un-shipped flavour from rotting on a machine
// that only ever builds one.
//
// TODAY'S READERS: the tty quoting DEFAULT (#222, owner decision on #181,
// 2026-08-31 - gnu follows coreutils' shell-escape, bsd keeps #180's raw bytes
// with POSIX `-q`). Ticket 6/7 (#224) adds `-G` itself and the colour switch on
// this same constant; it is named `g_flavor` for that letter, not for quoting.

namespace lesh::leshnici::coreutils {

enum class g_flavor : std::uint8_t {
	gnu,
	bsd,
};

// THE DEFAULT IS THE HOST PLATFORM, decided from the compiler's own predefines
// and not from `sys/param.h`'s `BSD` macro - that spelling needs an include to
// exist at all, and glibc ships a `sys/param.h` that DEFINES it, so testing it
// would call a Linux box a BSD exactly when someone added the include. The
// predefines below cost nothing to test, cannot be spoofed by a header, and
// name the five systems whose `ls -G` means colour. The CMake option
// `LESH_LS_G_FLAVOR=gnu|bsd` is an explicit OVERRIDE only - unset, nothing is
// defined and this decides.
#if defined(LESH_LS_G_FLAVOR_GNU) && defined(LESH_LS_G_FLAVOR_BSD)
#error "LESH_LS_G_FLAVOR_GNU and LESH_LS_G_FLAVOR_BSD are one choice, not two flags"
#elif defined(LESH_LS_G_FLAVOR_GNU)
inline constexpr g_flavor kGFlavor = g_flavor::gnu;
#elif defined(LESH_LS_G_FLAVOR_BSD)
inline constexpr g_flavor kGFlavor = g_flavor::bsd;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
inline constexpr g_flavor kGFlavor = g_flavor::bsd;
#else
inline constexpr g_flavor kGFlavor = g_flavor::gnu;
#endif

} // namespace lesh::leshnici::coreutils
