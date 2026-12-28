/* In the `order` preset's build only: each function reports its first call to
 * the file LESH_FUNCTION_TRACE names, as an offset into the image (see
 * tools/order_file.py). Called before main, on fibers and in forked children, so
 * it allocates nothing and makes its system calls itself: libc's names are stubs
 * of lesh's own (src/lazy_libsystem.c). */

#include <crt_externs.h>
#include <mach-o/ldsyms.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/fcntl.h>
#include <sys/syscall.h>

enum { kSlots = 1 << 16 };
static _Atomic uint32_t seen[kSlots];

/* The number of the call goes in x16; an error sets the carry flag. */
static long call(long number, long a, long b, long c) {
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x16 __asm__("x16") = number;
	__asm__ volatile("svc #0x80\ncsinv x0, x0, xzr, cc"
		: "+r"(x0), "+r"(x1) : "r"(x2), "r"(x16) : "memory", "cc", "x17");
	return x0;
}

/* The path is kept: a script run in place gets a new environment. */
static const char* path(void) {
	static char kept[1024];
	static _Atomic int state;
	if (atomic_load(&state) == 0) {
		static const char name[] = "LESH_FUNCTION_TRACE=";
		int found = 1;
		for (char** entry = *_NSGetEnviron(); entry != 0 && *entry != 0; ++entry) {
			int at = 0;
			while (name[at] != 0 && (*entry)[at] == name[at]) ++at;
			if (name[at] != 0) continue;
			int length = 0;
			while (length < 1023 && (*entry)[at + length] != 0) {
				kept[length] = (*entry)[at + length];
				++length;
			}
			found = 2;
			break;
		}
		atomic_store(&state, found);
	}
	return atomic_load(&state) == 2 ? kept : 0;
}

void __cyg_profile_func_enter_bare(void) {
	uint32_t offset = (uint32_t)((uintptr_t)__builtin_return_address(0) - (uintptr_t)&_mh_execute_header);
	for (uint32_t slot = offset * 2654435761u >> 16;; slot = (slot + 1) % kSlots) {
		uint32_t empty = 0;
		if (atomic_compare_exchange_strong(&seen[slot], &empty, offset)) break;
		if (empty == offset) return;
	}
	const char* to = path();
	if (to == 0) return;
	long fd = call(SYS_open, (long)to, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) return;
	call(SYS_write, fd, (long)&offset, sizeof offset);
	call(SYS_close, fd, 0, 0);
}
