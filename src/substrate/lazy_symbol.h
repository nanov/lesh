#pragma once
/* Lazy libSystem symbols on macOS: see lazy_symbol.c. */
#ifdef __cplusplus
extern "C" {
#endif

typedef void* (*lesh_dlsym_fn)(void*, const char*);

/* dlsym itself, found by walking libSystem's export trie; NULL on failure. */
lesh_dlsym_fn lesh_find_dlsym(void);

/* dlsym(RTLD_DEFAULT, name) through the cached finder; NULL if unavailable. */
void* lesh_lazy_symbol(const char* name);

#ifdef __cplusplus
}
#endif
