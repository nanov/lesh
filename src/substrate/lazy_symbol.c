/* dlsym found without importing it, so a feature nothing at exec needs can
 * bind its libSystem functions on first use instead of in the binary's import
 * list (tools/dynamic_surface.py holds the count). Used by sound's libc shim
 * and by the runtime's lazy fchdir. Compiled with -fno-builtin; macOS only,
 * elsewhere this file is empty. */

#if defined(__APPLE__)

#include "lazy_symbol.h"

#include <dlfcn.h>
#include <mach-o/loader.h>
#include <stdint.h>
#include <string.h>

/* In libdyld, beside dlsym. lesh imports it for its own path (main.cpp). */
extern int _NSGetExecutablePath(char* buf, uint32_t* size);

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

lesh_dlsym_fn lesh_find_dlsym(void) {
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
	return (lesh_dlsym_fn)((uintptr_t)h + offset);
}

/* Not thread-safe by design: a racing first call stores the same pointers. */
void* lesh_lazy_symbol(const char* name) {
	static lesh_dlsym_fn fn;
	static int tried;
	if (!tried) {
		fn = lesh_find_dlsym();
		tried = 1;
	}
	return fn != NULL ? fn(RTLD_DEFAULT, name) : NULL;
}

#endif
