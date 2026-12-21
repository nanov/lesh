#pragma once

/* SOUND'S LIBC, RESOLVED ON FIRST USE (#416; ADR-0025, "startup").
 *
 * Every libSystem function a dynamically linked binary names is bound by dyld
 * at exec, whether or not it is ever called: about 60-80 thousand
 * instructions each, measured. miniaudio, TinySoundFont, TinyMidiLoader and
 * lesh's own sound code need 34 that the rest of lesh does not (threads,
 * dlopen, a few math and stdio functions), which put ~2M instructions on
 * every `lesh -c true` for a sound that may never play.
 *
 * So on macOS every file of the sound target is compiled with this header
 * forced in first (`-include`), and these names become lesh_shim_* wrappers
 * (libc_shim.c). The threading, dlopen and stdio wrappers call through one
 * table of pointers, which `lesh_shim_load` fills with `dlsym` - itself found
 * without being imported, by reading libdyld's export trie from the image the
 * already-imported `_NSGetExecutablePath` lives in. The math wrappers are
 * computed from `pow` and `exp`, which lesh imports anyway.
 *
 * `lesh_shim_load` runs once, on the shell's thread, before anything else in
 * sound touches miniaudio (engine.cpp's detect); a failure makes sound
 * unavailable, like a machine with no audio device. Elsewhere this header
 * renames nothing: Linux links libdl and libpthread, and does not count. */

#if defined(__APPLE__)

#define dlopen lesh_shim_dlopen
#define dlsym lesh_shim_dlsym
#define dlclose lesh_shim_dlclose
#define pthread_create lesh_shim_pthread_create
#define pthread_join lesh_shim_pthread_join
#define pthread_attr_init lesh_shim_pthread_attr_init
#define pthread_attr_destroy lesh_shim_pthread_attr_destroy
#define pthread_attr_getschedparam lesh_shim_pthread_attr_getschedparam
#define pthread_attr_setinheritsched lesh_shim_pthread_attr_setinheritsched
#define pthread_attr_setschedparam lesh_shim_pthread_attr_setschedparam
#define pthread_attr_setschedpolicy lesh_shim_pthread_attr_setschedpolicy
#define pthread_attr_setstacksize lesh_shim_pthread_attr_setstacksize
#define pthread_cond_init lesh_shim_pthread_cond_init
#define pthread_cond_destroy lesh_shim_pthread_cond_destroy
#define pthread_cond_signal lesh_shim_pthread_cond_signal
#define pthread_cond_wait lesh_shim_pthread_cond_wait
#define pthread_cond_timedwait lesh_shim_pthread_cond_timedwait
#define pthread_mutex_init lesh_shim_pthread_mutex_init
#define pthread_mutex_destroy lesh_shim_pthread_mutex_destroy
#define pthread_mutex_lock lesh_shim_pthread_mutex_lock
#define pthread_mutex_unlock lesh_shim_pthread_mutex_unlock
#define sched_get_priority_max lesh_shim_sched_get_priority_max
#define sched_get_priority_min lesh_shim_sched_get_priority_min
#define gettimeofday lesh_shim_gettimeofday
#define fseek lesh_shim_fseek
#define ftell lesh_shim_ftell
#define wcsrtombs lesh_shim_wcsrtombs
#define exp2 lesh_shim_exp2
#define exp2f lesh_shim_exp2f
#define expf lesh_shim_expf
#define powf lesh_shim_powf
/* `pow` itself is imported already, but in the vendored C a constant base
 * turns it into `exp2` or `__exp10`, so there it goes through a wrapper the
 * compiler cannot see into (set on those targets only). */
#if defined(LESH_SHIM_POW)
#define pow lesh_shim_pow
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* Fills the table. True once it is filled; false, for good, if it cannot be. */
int lesh_shim_load(void);
#ifdef __cplusplus
}
#endif

#endif
