#pragma once

// The process's `environ`, assignable. On macOS through `_NSGetEnviron`, a
// function, which a run binds on first call; `environ` itself is data, which
// dyld binds at every launch (#435, src/lazy_libsystem.c).

#ifdef __APPLE__
#include <crt_externs.h>
#else
extern "C" char** environ;
#endif

namespace lesh {

inline char**& process_environ() noexcept {
#ifdef __APPLE__
	return *::_NSGetEnviron();
#else
	return ::environ;
#endif
}

} // namespace lesh
