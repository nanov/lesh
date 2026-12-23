#pragma once
/* Lazy libSystem symbols on macOS: see lazy_symbol.c. */
#ifdef __cplusplus
extern "C" {
#endif

/* dlsym(RTLD_DEFAULT, name); NULL if there is none. */
void* lesh_lazy_symbol(const char* name);

#ifdef __cplusplus
}
#endif
