/* The wrappers libc_shim.h renames sound's libc calls to (#416). Compiled
 * WITHOUT that header forced in, and with -fno-builtin, so `pow(2, x)` below
 * stays a call to `pow` instead of being turned back into `exp2`. See
 * libc_shim.h for why. macOS only; elsewhere this file is empty. */

#if defined(__APPLE__)

#include "../substrate/lazy_symbol.h"

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <wchar.h>

#define LESH_SHIM_TABLE(X)                                                                         \
	X(void*, dlopen, (const char*, int))                                                           \
	X(int, dlclose, (void*))                                                                       \
	X(int, pthread_create, (pthread_t*, const pthread_attr_t*, void* (*)(void*), void*))           \
	X(int, pthread_join, (pthread_t, void**))                                                      \
	X(int, pthread_attr_init, (pthread_attr_t*))                                                   \
	X(int, pthread_attr_destroy, (pthread_attr_t*))                                                \
	X(int, pthread_attr_getschedparam, (const pthread_attr_t*, struct sched_param*))               \
	X(int, pthread_attr_setinheritsched, (pthread_attr_t*, int))                                   \
	X(int, pthread_attr_setschedparam, (pthread_attr_t*, const struct sched_param*))               \
	X(int, pthread_attr_setschedpolicy, (pthread_attr_t*, int))                                    \
	X(int, pthread_attr_setstacksize, (pthread_attr_t*, size_t))                                   \
	X(int, pthread_cond_init, (pthread_cond_t*, const pthread_condattr_t*))                        \
	X(int, pthread_cond_destroy, (pthread_cond_t*))                                                \
	X(int, pthread_cond_signal, (pthread_cond_t*))                                                 \
	X(int, pthread_cond_wait, (pthread_cond_t*, pthread_mutex_t*))                                 \
	X(int, pthread_cond_timedwait, (pthread_cond_t*, pthread_mutex_t*, const struct timespec*))    \
	X(int, pthread_mutex_init, (pthread_mutex_t*, const pthread_mutexattr_t*))                     \
	X(int, pthread_mutex_destroy, (pthread_mutex_t*))                                              \
	X(int, pthread_mutex_lock, (pthread_mutex_t*))                                                 \
	X(int, pthread_mutex_unlock, (pthread_mutex_t*))                                               \
	X(int, sched_get_priority_max, (int))                                                          \
	X(int, sched_get_priority_min, (int))                                                          \
	X(int, gettimeofday, (struct timeval*, void*))                                                 \
	X(int, fseek, (FILE*, long, int))                                                              \
	X(long, ftell, (FILE*))                                                                        \
	X(size_t, wcsrtombs, (char*, const wchar_t**, size_t, mbstate_t*))

static struct {
#define LESH_SHIM_FIELD(ret, name, args) ret(*name) args;
	LESH_SHIM_TABLE(LESH_SHIM_FIELD)
#undef LESH_SHIM_FIELD
	lesh_dlsym_fn dlsym;
} table;

/* 0 not tried, 1 filled, -1 failed for good. Written once, on the shell's
 * thread, before any thread of sound's exists. */
static int state;

/* dlsym is found by substrate/lazy_symbol.c. */

int lesh_shim_load(void) {
	if (state != 0)
		return state > 0;
	state = -1;
	table.dlsym = lesh_find_dlsym();
	if (table.dlsym == NULL)
		return 0;
#define LESH_SHIM_RESOLVE(ret, name, args)                                                         \
	table.name = (ret(*) args)table.dlsym(RTLD_DEFAULT, #name);                                     \
	if (table.name == NULL)                                                                        \
		return 0;
	LESH_SHIM_TABLE(LESH_SHIM_RESOLVE)
#undef LESH_SHIM_RESOLVE
	state = 1;
	return 1;
}

/* --- the wrappers ---------------------------------------------------------- */

void* lesh_shim_dlsym(void* handle, const char* name) { return table.dlsym(handle, name); }
void* lesh_shim_dlopen(const char* path, int mode) { return table.dlopen(path, mode); }
int lesh_shim_dlclose(void* handle) { return table.dlclose(handle); }
int lesh_shim_pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*f)(void*), void* arg) {
	return table.pthread_create(t, a, f, arg);
}
int lesh_shim_pthread_join(pthread_t t, void** out) { return table.pthread_join(t, out); }
int lesh_shim_pthread_attr_init(pthread_attr_t* a) { return table.pthread_attr_init(a); }
int lesh_shim_pthread_attr_destroy(pthread_attr_t* a) { return table.pthread_attr_destroy(a); }
int lesh_shim_pthread_attr_getschedparam(const pthread_attr_t* a, struct sched_param* p) {
	return table.pthread_attr_getschedparam(a, p);
}
int lesh_shim_pthread_attr_setinheritsched(pthread_attr_t* a, int v) {
	return table.pthread_attr_setinheritsched(a, v);
}
int lesh_shim_pthread_attr_setschedparam(pthread_attr_t* a, const struct sched_param* p) {
	return table.pthread_attr_setschedparam(a, p);
}
int lesh_shim_pthread_attr_setschedpolicy(pthread_attr_t* a, int v) {
	return table.pthread_attr_setschedpolicy(a, v);
}
int lesh_shim_pthread_attr_setstacksize(pthread_attr_t* a, size_t v) {
	return table.pthread_attr_setstacksize(a, v);
}
int lesh_shim_pthread_cond_init(pthread_cond_t* c, const pthread_condattr_t* a) {
	return table.pthread_cond_init(c, a);
}
int lesh_shim_pthread_cond_destroy(pthread_cond_t* c) { return table.pthread_cond_destroy(c); }
int lesh_shim_pthread_cond_signal(pthread_cond_t* c) { return table.pthread_cond_signal(c); }
int lesh_shim_pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) { return table.pthread_cond_wait(c, m); }
int lesh_shim_pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* t) {
	return table.pthread_cond_timedwait(c, m, t);
}
int lesh_shim_pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) {
	return table.pthread_mutex_init(m, a);
}
int lesh_shim_pthread_mutex_destroy(pthread_mutex_t* m) { return table.pthread_mutex_destroy(m); }
int lesh_shim_pthread_mutex_lock(pthread_mutex_t* m) { return table.pthread_mutex_lock(m); }
int lesh_shim_pthread_mutex_unlock(pthread_mutex_t* m) { return table.pthread_mutex_unlock(m); }
int lesh_shim_sched_get_priority_max(int policy) { return table.sched_get_priority_max(policy); }
int lesh_shim_sched_get_priority_min(int policy) { return table.sched_get_priority_min(policy); }
int lesh_shim_gettimeofday(struct timeval* tv, void* tz) { return table.gettimeofday(tv, tz); }
int lesh_shim_fseek(FILE* f, long offset, int whence) { return table.fseek(f, offset, whence); }
long lesh_shim_ftell(FILE* f) { return table.ftell(f); }
size_t lesh_shim_wcsrtombs(char* dst, const wchar_t** src, size_t n, mbstate_t* state) {
	return table.wcsrtombs(dst, src, n, state);
}

/* Math, from what lesh already imports. pow's and exp's results are exact to
 * an ulp, far finer than any sample's 24 bits. NOT INLINED: -fno-builtin is a
 * property of this file's functions, and LTO would inline them into callers
 * without it, where `pow(2, x)` becomes `exp2` and `pow(10, x)` `__exp10`
 * again - imports. */
#define LESH_SHIM_MATH __attribute__((noinline))
LESH_SHIM_MATH double lesh_shim_pow(double x, double y) { return pow(x, y); }
LESH_SHIM_MATH double lesh_shim_exp2(double x) { return pow(2.0, x); }
LESH_SHIM_MATH float lesh_shim_exp2f(float x) { return (float)pow(2.0, (double)x); }
LESH_SHIM_MATH float lesh_shim_expf(float x) { return (float)exp((double)x); }
LESH_SHIM_MATH float lesh_shim_powf(float x, float y) { return (float)pow((double)x, (double)y); }

#endif
