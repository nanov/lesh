/* The wrappers libc_shim.h renames sound's libc calls to (#416). Compiled
 * WITHOUT that header forced in, and with -fno-builtin, so `pow(2, x)` below
 * stays a call to `pow` instead of being turned back into `exp2`. See
 * libc_shim.h for why. macOS only; elsewhere this file is empty. */

#if defined(__APPLE__)

#include <dlfcn.h>
#include <mach-o/loader.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <wchar.h>

/* In libdyld, beside dlsym. lesh imports it for its own path (main.cpp). */
extern int _NSGetExecutablePath(char* buf, uint32_t* size);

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

typedef void* (*dlsym_fn)(void*, const char*);

static struct {
#define LESH_SHIM_FIELD(ret, name, args) ret(*name) args;
	LESH_SHIM_TABLE(LESH_SHIM_FIELD)
#undef LESH_SHIM_FIELD
	dlsym_fn dlsym;
} table;

/* 0 not tried, 1 filled, -1 failed for good. Written once, on the shell's
 * thread, before any thread of sound's exists. */
static int state;

/* --- finding dlsym without importing it ------------------------------------- */

/* The Mach-O header of the image `inside` is in: the first page, walking
 * down, that starts with one. Every page between is that image's __TEXT. */
static const struct mach_header_64* image_of(const void* inside) {
	uintptr_t page = (uintptr_t)inside & ~(uintptr_t)4095;
	for (int i = 0; i < 4096 && page != 0; ++i, page -= 4096) {
		const struct mach_header_64* h = (const struct mach_header_64*)page;
		if (h->magic == MH_MAGIC_64 && h->filetype == MH_DYLIB)
			return h;
	}
	return NULL;
}

static uint64_t read_uleb(const uint8_t** p, const uint8_t* end) {
	uint64_t value = 0;
	unsigned shift = 0;
	while (*p < end) {
		const uint8_t byte = *(*p)++;
		if (shift < 64)
			value |= (uint64_t)(byte & 0x7f) << shift;
		shift += 7;
		if ((byte & 0x80) == 0)
			break;
	}
	return value;
}

/* `symbol`'s offset from the image's header, from its export trie. Only a
 * plain export counts: not a re-export, a resolver or thread-local data. */
static int trie_find(const uint8_t* start, const uint8_t* end, const char* symbol, uint64_t* offset) {
	const uint8_t* p = start;
	for (int depth = 0; depth < 128 && p < end; ++depth) {
		const uint64_t terminal = read_uleb(&p, end);
		if (*symbol == '\0') {
			if (terminal == 0)
				return 0;
			const uint64_t flags = read_uleb(&p, end);
			if ((flags & (EXPORT_SYMBOL_FLAGS_REEXPORT | EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER)) != 0 ||
			    (flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) != EXPORT_SYMBOL_FLAGS_KIND_REGULAR)
				return 0;
			*offset = read_uleb(&p, end);
			return 1;
		}
		if (terminal > (uint64_t)(end - p))
			return 0;
		p += terminal;
		if (p >= end)
			return 0;
		const uint8_t children = *p++;
		const uint8_t* next = NULL;
		for (uint8_t i = 0; i < children && p < end; ++i) {
			const char* s = symbol;
			while (p < end && *p != 0 && (char)*p == *s) {
				++p;
				++s;
			}
			const int whole_edge = p < end && *p == 0;
			while (p < end && *p != 0)
				++p;
			++p;
			const uint64_t child = read_uleb(&p, end);
			if (whole_edge && next == NULL) {
				if (child >= (uint64_t)(end - start))
					return 0;
				next = start + child;
				symbol = s;
				break;
			}
		}
		if (next == NULL)
			return 0;
		p = next;
	}
	return 0;
}

static dlsym_fn find_dlsym(void) {
	const struct mach_header_64* h = image_of((const void*)&_NSGetExecutablePath);
	if (h == NULL)
		return NULL;
	const uint8_t* cmd = (const uint8_t*)(h + 1);
	uint64_t text_vmaddr = 0, linkedit_vmaddr = 0, linkedit_fileoff = 0;
	int have_text = 0, have_linkedit = 0;
	uint32_t trie_off = 0, trie_size = 0;
	for (uint32_t i = 0; i < h->ncmds; ++i) {
		const struct load_command* lc = (const struct load_command*)cmd;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64* seg = (const struct segment_command_64*)cmd;
			if (strcmp(seg->segname, SEG_TEXT) == 0) {
				text_vmaddr = seg->vmaddr;
				have_text = 1;
			} else if (strcmp(seg->segname, SEG_LINKEDIT) == 0) {
				linkedit_vmaddr = seg->vmaddr;
				linkedit_fileoff = seg->fileoff;
				have_linkedit = 1;
			}
		} else if (lc->cmd == LC_DYLD_EXPORTS_TRIE) {
			const struct linkedit_data_command* d = (const struct linkedit_data_command*)cmd;
			trie_off = d->dataoff;
			trie_size = d->datasize;
		} else if ((lc->cmd == LC_DYLD_INFO || lc->cmd == LC_DYLD_INFO_ONLY) && trie_size == 0) {
			const struct dyld_info_command* d = (const struct dyld_info_command*)cmd;
			trie_off = d->export_off;
			trie_size = d->export_size;
		}
		cmd += lc->cmdsize;
	}
	if (!have_text || !have_linkedit || trie_size == 0)
		return NULL;
	const uintptr_t slide = (uintptr_t)h - (uintptr_t)text_vmaddr;
	const uint8_t* trie = (const uint8_t*)(slide + linkedit_vmaddr - linkedit_fileoff + trie_off);
	uint64_t offset = 0;
	if (!trie_find(trie, trie + trie_size, "_dlsym", &offset))
		return NULL;
	return (dlsym_fn)((uintptr_t)h + offset);
}

int lesh_shim_load(void) {
	if (state != 0)
		return state > 0;
	state = -1;
	table.dlsym = find_dlsym();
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
