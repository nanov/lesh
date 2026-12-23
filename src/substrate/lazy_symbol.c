/* A libSystem function looked up when it is first wanted, so that it is not in
 * the binary's import list (tools/dynamic_surface.py holds the count). For the
 * functions lesh calls by name, src/lazy_libsystem.c does this under the call;
 * this is for one the SDK may not declare. macOS only, elsewhere this file is
 * empty. */

#if defined(__APPLE__)

#include "lazy_symbol.h"

#include <dlfcn.h>

void* lesh_lazy_symbol(const char* name) { return dlsym(RTLD_DEFAULT, name); }

#endif
