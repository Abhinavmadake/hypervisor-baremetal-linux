#ifndef FDT_H
#define FDT_H

#include <stdint.h>
#include <stddef.h>

// Minimal flattened-device-tree (DTB) writer, enough to describe our
// virtual platform to Linux. Produces a v17 blob; no external deps.

typedef struct {
    uint8_t  *struct_buf;
    size_t    struct_len, struct_cap;
    char     *strings_buf;
    size_t    strings_len, strings_cap;
    int       depth;
    int       oom;
} fdt_t;

void   fdt_init(fdt_t *f);
void   fdt_free(fdt_t *f);
void   fdt_begin_node(fdt_t *f, const char *name);
void   fdt_end_node(fdt_t *f);
void   fdt_prop(fdt_t *f, const char *name, const void *data, size_t len);
void   fdt_prop_str(fdt_t *f, const char *name, const char *s);
// Multiple NUL-separated strings: pass total length including final NUL.
void   fdt_prop_u32(fdt_t *f, const char *name, uint32_t v);
void   fdt_prop_u64(fdt_t *f, const char *name, uint64_t v);
void   fdt_prop_cells(fdt_t *f, const char *name, int n, const uint32_t *cells);
void   fdt_prop_empty(fdt_t *f, const char *name);
// Serialize into out (capacity max). Returns total size, or 0 on error.
size_t fdt_finish(fdt_t *f, void *out, size_t max);

#endif
