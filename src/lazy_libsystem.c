/* libSystem bound on first call, not at launch (#435, ADR-0019 "Lazy
 * libSystem").
 *
 * dyld binds every function a binary names before main runs, called or not, and
 * each one costs about 47 thousand instructions: libSystem re-exports some forty
 * libraries and dyld asks them in turn. lesh names about 200, and `lesh -c true`
 * calls about 40.
 *
 * So the functions below are defined HERE, inside the binary, as stubs. A stub
 * jumps through a slot; an empty slot is filled with `dlsym` and the call goes
 * on. Callers, LuaJIT included, are unchanged: the linker takes a definition in
 * an object file before one in a dylib. A filled stub costs what the linker's
 * own stub costs plus one untaken branch, and `dlsym` costs less than half of
 * what the bind did, so a function every run calls belongs here too.
 *
 * A NEW IMPORT (tools/dynamic_surface.py fails on it) gets a line here. What
 * must NOT be here: data (`__stdoutp`), and `dlsym`.
 *
 * TWO PLACES MUST NOT CALL dlsym, a signal handler and a child between fork and
 * exec, so what they call is filled ahead of them: see `prepared`.
 *
 * Release lesh and release lesh_tests on arm64 macOS only. Debug keeps dyld's
 * binding, because the sanitizers interpose it. */

#if defined(__APPLE__) && defined(__aarch64__)

#include <dlfcn.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

#define LESH_LAZY_FUNCTIONS(X) \
	X(_NSGetExecutablePath) X(__error) \
	X(__clear_cache) X(__cxa_atexit) X(__darwin_check_fd_set_overflow) X(__deregister_frame) \
	X(__maskrune) X(__memcpy_chk) X(__register_frame) X(__stack_chk_fail) X(__toupper) \
	X(__udivti3) X(_exit) X(_NSGetEnviron) X(_tlv_atexit) X(_Unwind_DeleteException) \
	X(_Unwind_GetCFA) X(_Unwind_GetIP) X(_Unwind_RaiseException) X(_Unwind_SetGR) \
	X(_Unwind_SetIP) X(abort) X(access) X(acl_free) X(acl_get_entry) X(acl_get_link_np) \
	X(acl_to_text) X(acos) X(arc4random_buf) X(asin) X(atan) X(atan2) X(atexit) X(bzero) \
	X(calloc) X(chdir) X(clearerr) X(clock_gettime) X(close) X(closedir) X(confstr) X(connect) \
	X(cos) X(cosh) X(dirfd) X(dlopen) X(dup2) X(endgrent) X(endpwent) X(endservent) X(execve) X(exit) X(exp) X(fchmod) X(fchown) X(fclose) \
	X(fcntl) X(feof) X(ferror) X(fflush) X(fgets) X(fileno) X(flock) X(fmod) X(fnmatch) X(fopen) X(fork) \
	X(fprintf) X(fpurge) X(fputc) X(fputs) X(fread) X(free) X(freelocale) X(frexp) X(fstat) \
	X(fstatfs) X(fsync) X(ftruncate) X(fwrite) X(getcwd) X(getattrlistbulk) X(getegid) X(getentropy) X(getenv) X(getfsstat) \
	X(geteuid) X(getgid) X(getgrent) X(getgrgid) X(getgrnam) X(getgroups) X(gethostname) X(getpgid) X(getpgrp) X(getpid) X(getppid) X(getpwent) X(getpwnam) \
	X(getpwuid) X(getrlimit) X(getrusage) X(getservent) X(getuid) X(getxattr) X(grantpt) X(ioctl) X(isatty) X(kevent64) \
	X(kill) X(kqueue) X(ldexp) X(listxattr) X(localtime_r) X(log) X(log10) X(log2) X(lseek) \
	X(lstat) X(malloc) X(mbstowcs_l) X(memchr) X(memcmp) X(memcpy) X(memmove) X(memset) \
	X(memset_pattern16) X(mkdir) X(mkstemp) X(mktime) X(mmap) X(modf) X(mprotect) X(munmap) X(newlocale) X(nl_langinfo_l) \
	X(open) X(opendir) X(os_sync_wait_on_address_with_timeout) X(os_sync_wake_by_address_all) X(pipe) X(poll) X(posix_spawn) X(posix_spawn_file_actions_addchdir_np) \
	X(posix_spawn_file_actions_adddup2) X(posix_spawn_file_actions_destroy) \
	X(posix_spawn_file_actions_init) X(posix_spawnattr_destroy) X(posix_spawnattr_init) X(posix_spawnattr_set_qos_class_np) \
	X(posix_spawnattr_setflags) X(posix_spawnattr_setpgroup) X(posix_spawnattr_setsigdefault) \
	X(posix_spawnattr_setsigmask) X(posix_openpt) X(pow) X(pread) X(printf) X(malloc_size) X(malloc_zone_statistics) X(proc_pid_rusage) X(pthread_atfork) \
	X(pthread_sigmask) X(pthread_threadid_np) X(ptsname) X(putchar) X(puts) X(raise) X(read) X(readdir) \
	X(readlink) X(realloc) X(realpath$DARWIN_EXTSN) X(regcomp) X(regwcomp) X(regerror) X(regexec) X(regfree) \
	X(rename) X(rmdir) X(select) X(setenv) X(setgrent) X(setitimer) X(setpgid) X(setpwent) X(setrlimit) X(setservent) X(setsid) X(setvbuf) X(sigaction) X(signal) X(sigprocmask) X(sin) X(sinh) \
	X(snprintf) X(socket) X(sscanf) X(stat) X(statfs) X(strchr) X(strcmp) X(strcoll_l) X(strcpy) \
	X(strcspn) X(strerror) X(strftime) X(strlen) X(strncmp) X(strncpy) X(strpbrk) X(strptime) X(strrchr) X(strsignal) X(strspn) \
	X(strtod) X(strtoull) X(symlink) X(sysconf) X(sysctlbyname) X(tan) X(tanh) X(tcflush) X(tcgetattr) X(tcgetpgrp) X(tcsetattr) X(unlockpt) \
	X(tcsetpgrp) X(time) X(ttyname) X(tzset) X(umask) X(uname) X(unlink) X(unsetenv) X(uselocale) X(vfprintf) X(vsnprintf) \
	X(waitid) X(waitpid) X(wcscoll_l) X(wmemchr) X(write) X(writev) \
	X(acosh) X(asinh) X(atanh) X(cbrt) X(erf) X(erfc) X(expm1) X(hypot) X(gmtime_r) X(ilogb) X(j0) X(j1) \
	X(jn) X(lgamma_r) X(log1p) X(logb) X(nextafter) X(tgamma) X(y0) X(y1) X(yn)

/* The slots are zero-fill, so they add no fixup. x16 and x17 are the registers the ABI leaves to stubs. */
#define LESH_LAZY_STUB(name)                                                                       \
	__asm__(".text\n"                                                                              \
	        ".private_extern \"_" #name "\"\n"                                                     \
	        ".globl \"_" #name "\"\n"                                                              \
	        ".p2align 2\n"                                                                         \
	        "\"_" #name "\":\n"                                                                    \
	        "  adrp x17, \"_lesh_slot_" #name "\"@PAGE\n"                                          \
	        "  ldr x16, [x17, \"_lesh_slot_" #name "\"@PAGEOFF]\n"                                 \
	        "  cbz x16, 1f\n"                                                                      \
	        "  br x16\n"                                                                           \
	        "1: add x17, x17, \"_lesh_slot_" #name "\"@PAGEOFF\n"                                  \
	        "  adrp x16, \"l_lesh_name_" #name "\"@PAGE\n"                                         \
	        "  add x16, x16, \"l_lesh_name_" #name "\"@PAGEOFF\n"                                  \
	        "  b _lesh_lazy_enter\n"                                                               \
	        ".private_extern \"_lesh_slot_" #name "\"\n"                                           \
	        ".globl \"_lesh_slot_" #name "\"\n"                                                    \
	        ".zerofill __DATA,__bss,\"_lesh_slot_" #name "\",8,3\n"                                \
	        ".section __TEXT,__cstring,cstring_literals\n"                                         \
	        "\"l_lesh_name_" #name "\": .asciz \"" #name "\"\n"                                    \
	        ".text\n");
LESH_LAZY_FUNCTIONS(LESH_LAZY_STUB)

/* A stub's first call: every argument register saved, the slot in x17 and the
 * name in x16 handed to C, and the call made as if the slot had been full. A
 * variadic call's arguments are on the stack above, untouched. */
__asm__(".text\n"
        ".private_extern _lesh_lazy_enter\n"
        ".globl _lesh_lazy_enter\n"
        ".p2align 2\n"
        "_lesh_lazy_enter:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  stp q0, q1, [sp, #-32]!\n"
        "  stp q2, q3, [sp, #-32]!\n"
        "  stp q4, q5, [sp, #-32]!\n"
        "  stp q6, q7, [sp, #-32]!\n"
        "  stp x0, x1, [sp, #-16]!\n"
        "  stp x2, x3, [sp, #-16]!\n"
        "  stp x4, x5, [sp, #-16]!\n"
        "  stp x6, x7, [sp, #-16]!\n"
        "  stp x8, xzr, [sp, #-16]!\n"
        "  mov x0, x16\n"
        "  mov x1, x17\n"
        "  bl _lesh_lazy_fill\n"
        "  mov x16, x0\n"
        "  ldp x8, xzr, [sp], #16\n"
        "  ldp x6, x7, [sp], #16\n"
        "  ldp x4, x5, [sp], #16\n"
        "  ldp x2, x3, [sp], #16\n"
        "  ldp x0, x1, [sp], #16\n"
        "  ldp q6, q7, [sp], #32\n"
        "  ldp q4, q5, [sp], #32\n"
        "  ldp q2, q3, [sp], #32\n"
        "  ldp q0, q1, [sp], #32\n"
        "  ldp x29, x30, [sp], #16\n"
        "  br x16\n");

#define SLOT(name) extern void* slot_##name __asm__("_lesh_slot_" #name)
#define ROW(name) {#name, &slot_##name}
SLOT(__error);
SLOT(_exit);
SLOT(chdir);
SLOT(clock_gettime);
SLOT(close);
SLOT(dup2);
SLOT(execve);
SLOT(fcntl);
SLOT(fork);
SLOT(getpgrp);
SLOT(getpid);
SLOT(getppid);
SLOT(kill);
SLOT(open);
SLOT(pipe);
SLOT(pthread_sigmask);
SLOT(raise);
SLOT(setitimer);
SLOT(setpgid);
SLOT(sigaction);
SLOT(sigprocmask);
SLOT(tcgetattr);
SLOT(tcgetpgrp);
SLOT(tcsetattr);
SLOT(tcsetpgrp);
SLOT(write);

struct row {
	const char* name;
	void** slot;
};

/* sigaction: SIGPIPE's handler, `die_of_sigpipe`, and SIGINT's,
 * `record_interrupt`, whose kill waits for a fork (runtime/signals.cpp). */
static const struct row for_sigpipe[] = {ROW(__error), ROW(_exit), ROW(getpid),
                                         ROW(pthread_sigmask), ROW(raise), {0}};
/* tcgetattr and pipe: the prompt's handlers, `fish_style_handler` (ui/loop.cpp)
 * and `fatal_restore_handler` (ui/tty.cpp), installed after both. */
static const struct row for_handlers[] = {ROW(getpgrp), ROW(getpid),    ROW(raise), ROW(sigaction),
                                          ROW(tcgetpgrp), ROW(tcsetattr), ROW(write), {0}};
/* setitimer: the CPU tick's handler, `take_cpu_tick`. sigaction comes before it
 * and binds __error. */
static const struct row for_tick[] = {ROW(clock_gettime), {0}};
/* fork: the child's way to its exec. In the parent once, or every child would
 * fill them again in its own copy. */
static const struct row for_child[] = {
	ROW(_exit),  ROW(chdir),     ROW(close),       ROW(dup2),      ROW(execve), ROW(fcntl),
	ROW(getpid), ROW(getppid),   ROW(kill),        ROW(open),      ROW(setpgid),
	ROW(sigaction), ROW(sigprocmask), ROW(tcsetpgrp), ROW(write), {0}};

static const struct {
	void** first;
	const struct row* rows;
} prepared[] = {
	{&slot_sigaction, for_sigpipe},
	{&slot_tcgetattr, for_handlers},
	{&slot_pipe, for_handlers},
	{&slot_fork, for_child},
	{&slot_setitimer, for_tick},
};

static void* fill(const char* name, void** slot) {
	/* Through the pointer table and not a stub: the one stub would be alone on a
	 * page that a start reads for nothing else (#418). */
	void* (*volatile find)(void*, const char*) = dlsym;
	void* found = find(RTLD_NEXT, name);
	if (found == NULL) {
		/* dyld's own answer to a missing symbol, given later. */
		static int failed;
		static const char text[] = "lesh: libSystem has no ";
		if (failed)
			__builtin_trap();
		failed = 1;
		(void)write(STDERR_FILENO, text, sizeof text - 1);
		(void)write(STDERR_FILENO, name, strlen(name));
		(void)write(STDERR_FILENO, "\n", 1);
		__builtin_trap();
	}
	/* Sound's threads may fill the same slot: both store one value. */
	__atomic_store_n(slot, found, __ATOMIC_RELEASE);
	return found;
}

__attribute__((used)) void* lesh_lazy_fill(const char* name, void** slot) {
	/* errno below is a call to __error, so its own slot comes first. */
	if (slot == &slot___error)
		return fill(name, slot);
	const int saved = errno;
	for (size_t i = 0; i < sizeof prepared / sizeof prepared[0]; ++i)
		if (prepared[i].first == slot)
			for (const struct row* r = prepared[i].rows; r->name != NULL; ++r)
				if (*r->slot == NULL)
					(void)fill(r->name, r->slot);
	void* const found = fill(name, slot);
	errno = saved;
	return found;
}

#ifdef LESH_LAZY_TABLE
/* For the release lesh_tests: every name with its slot. */
#define LESH_LAZY_SLOT_OF(name) extern void* table_slot_##name __asm__("_lesh_slot_" #name);
#define LESH_LAZY_ROW(name) {#name, &table_slot_##name},
LESH_LAZY_FUNCTIONS(LESH_LAZY_SLOT_OF)
const struct row lesh_lazy_table[] = {LESH_LAZY_FUNCTIONS(LESH_LAZY_ROW){0}};
#endif

#endif
