#include "fdt.h"
#include <stdlib.h>
#include <string.h>

#define FDT_MAGIC       0xd00dfeed
#define FDT_BEGIN_NODE  0x1
#define FDT_END_NODE    0x2
#define FDT_PROP        0x3
#define FDT_END         0x9

static uint32_t be32(uint32_t v) { return __builtin_bswap32(v); }

static void ensure(fdt_t *f, size_t extra) {
    if (f->struct_len + extra > f->struct_cap) {
        size_t ncap = f->struct_cap ? f->struct_cap * 2 : 4096;
        while (ncap < f->struct_len + extra) ncap *= 2;
        uint8_t *nb = realloc(f->struct_buf, ncap);
        if (!nb) { f->oom = 1; return; }
        f->struct_buf = nb; f->struct_cap = ncap;
    }
}

static void put32(fdt_t *f, uint32_t v) {
    ensure(f, 4);
    if (f->oom) return;
    uint32_t b = be32(v);
    memcpy(f->struct_buf + f->struct_len, &b, 4);
    f->struct_len += 4;
}

static void put_bytes(fdt_t *f, const void *p, size_t len) {
    size_t padded = (len + 3) & ~(size_t)3;
    ensure(f, padded);
    if (f->oom) return;
    memcpy(f->struct_buf + f->struct_len, p, len);
    memset(f->struct_buf + f->struct_len + len, 0, padded - len);
    f->struct_len += padded;
}

// Intern a property name into the strings block, deduplicating.
static uint32_t str_off(fdt_t *f, const char *name) {
    size_t nlen = strlen(name) + 1;
    for (size_t o = 0; o + nlen <= f->strings_len; ) {
        if (strcmp(f->strings_buf + o, name) == 0) return (uint32_t)o;
        o += strlen(f->strings_buf + o) + 1;
    }
    if (f->strings_len + nlen > f->strings_cap) {
        size_t ncap = f->strings_cap ? f->strings_cap * 2 : 1024;
        while (ncap < f->strings_len + nlen) ncap *= 2;
        char *nb = realloc(f->strings_buf, ncap);
        if (!nb) { f->oom = 1; return 0; }
        f->strings_buf = nb; f->strings_cap = ncap;
    }
    memcpy(f->strings_buf + f->strings_len, name, nlen);
    uint32_t off = (uint32_t)f->strings_len;
    f->strings_len += nlen;
    return off;
}

void fdt_init(fdt_t *f) { memset(f, 0, sizeof(*f)); }

void fdt_free(fdt_t *f) {
    free(f->struct_buf);
    free(f->strings_buf);
    memset(f, 0, sizeof(*f));
}

void fdt_begin_node(fdt_t *f, const char *name) {
    put32(f, FDT_BEGIN_NODE);
    put_bytes(f, name, strlen(name) + 1);
    f->depth++;
}

void fdt_end_node(fdt_t *f) {
    put32(f, FDT_END_NODE);
    f->depth--;
}

void fdt_prop(fdt_t *f, const char *name, const void *data, size_t len) {
    uint32_t noff = str_off(f, name);
    put32(f, FDT_PROP);
    put32(f, (uint32_t)len);
    put32(f, noff);
    if (len) put_bytes(f, data, len);
}

void fdt_prop_str(fdt_t *f, const char *name, const char *s) {
    fdt_prop(f, name, s, strlen(s) + 1);
}

void fdt_prop_u32(fdt_t *f, const char *name, uint32_t v) {
    uint32_t b = be32(v);
    fdt_prop(f, name, &b, 4);
}

void fdt_prop_u64(fdt_t *f, const char *name, uint64_t v) {
    uint32_t b[2] = { be32((uint32_t)(v >> 32)), be32((uint32_t)v) };
    fdt_prop(f, name, b, 8);
}

void fdt_prop_cells(fdt_t *f, const char *name, int n, const uint32_t *cells) {
    uint32_t tmp[32];
    if (n > 32) return;
    for (int i = 0; i < n; i++) tmp[i] = be32(cells[i]);
    fdt_prop(f, name, tmp, (size_t)n * 4);
}

void fdt_prop_empty(fdt_t *f, const char *name) {
    fdt_prop(f, name, NULL, 0);
}

size_t fdt_finish(fdt_t *f, void *out, size_t max) {
    put32(f, FDT_END);
    if (f->oom || f->depth != 0) return 0;

    size_t hdr = 40;
    size_t rsv = 16;                       // one empty reserve entry
    size_t str_sz = (f->strings_len + 3) & ~(size_t)3;
    size_t total = hdr + rsv + f->struct_len + str_sz;
    if (total > max) return 0;

    uint8_t *o = out;
    memset(o, 0, total);
    uint32_t *h = (uint32_t *)o;
    h[0] = be32(FDT_MAGIC);
    h[1] = be32((uint32_t)total);
    h[2] = be32((uint32_t)(hdr + rsv));            // off_dt_struct
    h[3] = be32((uint32_t)(hdr + rsv + f->struct_len)); // off_dt_strings
    h[4] = be32((uint32_t)hdr);                    // off_mem_rsvmap
    h[5] = be32(17);                               // version
    h[6] = be32(16);                               // last_comp_version
    h[7] = be32(0);                                // boot_cpuid_phys
    h[8] = be32((uint32_t)f->strings_len);         // size_dt_strings
    h[9] = be32((uint32_t)f->struct_len);          // size_dt_struct
    memcpy(o + hdr + rsv, f->struct_buf, f->struct_len);
    memcpy(o + hdr + rsv + f->struct_len, f->strings_buf, f->strings_len);
    return total;
}
