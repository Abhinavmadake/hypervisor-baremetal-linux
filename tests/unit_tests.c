// ---------------------------------------------------------------------------
// Pure-logic unit tests for the hypervisor's host-side building blocks.
//
// These exercise fdt.c (device-tree writer), linux_guest.c's arm64 Image
// loader + DTB generator, and the PL011 UART model. None of this touches
// Hypervisor.framework, so the suite runs anywhere with no entitlements.
//
//   build:  clang -Wall -I<root> -o unit_tests unit_tests.c linux_guest.c fdt.c
//   run:    ./unit_tests [scratch_dir]     (scratch_dir defaults to $TMPDIR)
//
// Exit code is 0 iff every check passed.
// ---------------------------------------------------------------------------
#include "fdt.h"
#include "linux_guest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <fcntl.h>

// -------- tiny test framework ---------------------------------------------
static int g_pass = 0, g_fail = 0;
static const char *g_group = "";

#define GROUP(n)  do { g_group = (n); printf("\n== %s ==\n", (n)); } while (0)
#define CHECK(cond, ...) do {                                               \
        if (cond) { g_pass++; }                                            \
        else {                                                             \
            g_fail++;                                                      \
            printf("  [FAIL] (%s:%d) ", __FILE__, __LINE__);               \
            printf(__VA_ARGS__); printf("\n");                             \
        }                                                                  \
    } while (0)

static const char *g_scratch = "/tmp";
// Rotating buffers so two scratch() calls in one statement don't alias.
static const char *scratch(const char *name) {
    static char bufs[4][1024];
    static int idx = 0;
    char *b = bufs[idx++ & 3];
    snprintf(b, 1024, "%s/%s", g_scratch, name);
    return b;
}

// -------- little-endian writers for crafting arm64 Image headers ----------
static void put_u32le(uint8_t *b, size_t o, uint32_t v) {
    b[o] = v; b[o+1] = v >> 8; b[o+2] = v >> 16; b[o+3] = v >> 24;
}
static void put_u64le(uint8_t *b, size_t o, uint64_t v) {
    for (int i = 0; i < 8; i++) b[o+i] = (uint8_t)(v >> (8*i));
}

// Write a fake but structurally valid arm64 Image (>= 64-byte header).
static int make_image(const char *path, uint64_t text_off, uint64_t img_sz,
                      uint64_t flags, int good_magic, size_t total) {
    if (total < 64) total = 64;
    uint8_t *b = calloc(1, total);
    if (!b) return -1;
    put_u32le(b, 0, 0x14000000u);                 // code0: a plausible branch
    put_u64le(b, 8, text_off);
    put_u64le(b, 16, img_sz);
    put_u64le(b, 24, flags);
    put_u32le(b, 56, good_magic ? 0x644d5241u : 0xdeadbeefu); // "ARM\x64" @0x38
    FILE *f = fopen(path, "wb");
    if (!f) { free(b); return -1; }
    fwrite(b, 1, total, f);
    fclose(f);
    free(b);
    return 0;
}

static int make_blob(const char *path, uint8_t b0, uint8_t b1, size_t total) {
    if (total < 1) total = 1;
    uint8_t *b = calloc(1, total);
    if (!b) return -1;
    b[0] = b0; if (total > 1) b[1] = b1;
    FILE *f = fopen(path, "wb");
    if (!f) { free(b); return -1; }
    fwrite(b, 1, total, f);
    fclose(f);
    free(b);
    return 0;
}

// -------- minimal DTB reader for validating what we emit ------------------
static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

typedef struct {
    const uint8_t *blob;
    uint32_t total, off_struct, off_strings, size_struct, size_strings, version;
} dtb_t;

static int dtb_open(dtb_t *d, const uint8_t *blob) {
    if (rd_be32(blob) != 0xd00dfeedu) return -1;
    d->blob         = blob;
    d->total        = rd_be32(blob + 4);
    d->off_struct   = rd_be32(blob + 8);
    d->off_strings  = rd_be32(blob + 12);
    d->version      = rd_be32(blob + 20);
    d->size_strings = rd_be32(blob + 32);
    d->size_struct  = rd_be32(blob + 36);
    return 0;
}

// Walk the struct block. Verifies brace balance + terminating END token.
// Optionally counts nodes whose name starts with `prefix`, and captures the
// value of the first string property named `want_prop` seen anywhere.
static int dtb_walk(dtb_t *d, const char *prefix, int *count,
                    const char *want_prop, char *out, size_t outlen) {
    const uint8_t *p   = d->blob + d->off_struct;
    const uint8_t *end = p + d->size_struct;
    const char *strs   = (const char *)(d->blob + d->off_strings);
    int depth = 0, saw_end = 0;
    if (count) *count = 0;
    while (p + 4 <= end) {
        uint32_t tok = rd_be32(p); p += 4;
        if (tok == 0x1) {                          // FDT_BEGIN_NODE
            const char *name = (const char *)p;
            size_t nl = strnlen(name, (size_t)(end - p));
            if (prefix && count && strncmp(name, prefix, strlen(prefix)) == 0)
                (*count)++;
            p += (nl + 1 + 3) & ~(size_t)3;
            depth++;
        } else if (tok == 0x2) {                   // FDT_END_NODE
            depth--;
            if (depth < 0) return -10;
        } else if (tok == 0x3) {                   // FDT_PROP
            if (p + 8 > end) return -11;
            uint32_t len = rd_be32(p), noff = rd_be32(p + 4); p += 8;
            const char *pname = strs + noff;
            if (want_prop && out && len && strcmp(pname, want_prop) == 0) {
                size_t n = len < outlen ? len : outlen - 1;
                memcpy(out, p, n); out[n] = 0;
            }
            p += (len + 3) & ~(size_t)3;
        } else if (tok == 0x4) {                   // FDT_NOP
            /* nothing */
        } else if (tok == 0x9) {                   // FDT_END
            saw_end = 1; break;
        } else {
            return -12;                            // corrupt token stream
        }
    }
    if (depth != 0) return -13;
    if (!saw_end)   return -14;
    return 0;
}

static int blob_contains(const uint8_t *blob, size_t n, const char *needle) {
    return memmem(blob, n, needle, strlen(needle)) != NULL;
}

// ===========================================================================
// fdt.c
// ===========================================================================
static void test_fdt(void) {
    GROUP("fdt.c device-tree writer");
    uint8_t buf[4096];

    // 1) Balanced minimal tree serializes and re-parses cleanly.
    {
        fdt_t f; fdt_init(&f);
        fdt_begin_node(&f, "");
        fdt_prop_u32(&f, "#address-cells", 2);
        fdt_prop_str(&f, "model", "unit-test");
        fdt_begin_node(&f, "child");
        fdt_prop_empty(&f, "flag");
        fdt_end_node(&f);
        fdt_end_node(&f);
        size_t n = fdt_finish(&f, buf, sizeof(buf));
        fdt_free(&f);
        CHECK(n > 0, "minimal tree should serialize");
        dtb_t d;
        CHECK(n && dtb_open(&d, buf) == 0, "magic should be 0xd00dfeed");
        if (n) {
            CHECK(d.total == n, "totalsize header (%u) == returned size (%zu)", d.total, n);
            CHECK(d.version == 17, "version should be 17, got %u", d.version);
            char model[32] = {0};
            int rc = dtb_walk(&d, NULL, NULL, "model", model, sizeof(model));
            CHECK(rc == 0, "struct block should be well-formed (rc=%d)", rc);
            CHECK(strcmp(model, "unit-test") == 0, "model prop round-trips, got '%s'", model);
        }
    }

    // 2) Unbalanced tree (missing end_node) must be rejected.
    {
        fdt_t f; fdt_init(&f);
        fdt_begin_node(&f, "");
        fdt_begin_node(&f, "orphan");
        fdt_end_node(&f);                          // only closes 'orphan'
        size_t n = fdt_finish(&f, buf, sizeof(buf));
        fdt_free(&f);
        CHECK(n == 0, "unbalanced tree must fail finish, got %zu", n);
    }

    // 3) Output buffer too small -> 0, no overflow.
    {
        fdt_t f; fdt_init(&f);
        fdt_begin_node(&f, "");
        fdt_prop_str(&f, "compatible", "something-long-enough");
        fdt_end_node(&f);
        uint8_t tiny[8];
        size_t n = fdt_finish(&f, tiny, sizeof(tiny));
        fdt_free(&f);
        CHECK(n == 0, "must refuse to serialize into an 8-byte buffer, got %zu", n);
    }

    // 4) Property-name interning deduplicates.
    {
        fdt_t f; fdt_init(&f);
        fdt_begin_node(&f, "");
        fdt_begin_node(&f, "a"); fdt_prop_u32(&f, "dupname", 1); fdt_end_node(&f);
        fdt_begin_node(&f, "b"); fdt_prop_u32(&f, "dupname", 2); fdt_end_node(&f);
        fdt_begin_node(&f, "c"); fdt_prop_u32(&f, "dupname", 3); fdt_end_node(&f);
        fdt_end_node(&f);
        size_t n = fdt_finish(&f, buf, sizeof(buf));
        fdt_free(&f);
        dtb_t d;
        CHECK(n && dtb_open(&d, buf) == 0, "dedup tree parses");
        if (n) {
            // "dupname" appears once in the strings block.
            const uint8_t *strs = buf + d.off_strings;
            int occ = 0;
            for (size_t o = 0; o + 8 <= d.size_strings; o++)
                if (memcmp(strs + o, "dupname", 8) == 0) occ++;
            CHECK(occ == 1, "prop name should be interned once, saw %d", occ);
        }
    }

    // 5) fdt_prop_cells with n>32 is a documented no-op (not a crash/overflow).
    {
        uint32_t big[40];
        for (int i = 0; i < 40; i++) big[i] = (uint32_t)i;
        fdt_t f; fdt_init(&f);
        fdt_begin_node(&f, "");
        fdt_prop_cells(&f, "toobig", 40, big);     // ignored
        fdt_prop_str(&f, "ok", "yes");
        fdt_end_node(&f);
        size_t n = fdt_finish(&f, buf, sizeof(buf));
        fdt_free(&f);
        CHECK(n > 0, "tree with an over-long cells prop still finishes");
        CHECK(n && !blob_contains(buf, n, "toobig"),
              "the over-long 'toobig' property must be dropped, not written");
    }
}

// ===========================================================================
// linux_guest.c :: linux_build_dtb
// ===========================================================================
static void test_build_dtb(void) {
    GROUP("linux_guest.c device tree");
    size_t cap = 0x200000;
    uint8_t *buf = malloc(cap);

    linux_dtb_params_t p;
    memset(&p, 0, sizeof(p));
    p.ram_base = 0x80000000ULL; p.ram_size = 512ULL << 20;
    p.cmdline  = "console=ttyAMA0 earlycon test=abc123";
    p.initrd_start = 0x82000000ULL; p.initrd_end = 0x82400000ULL;
    p.num_cpus = 4;
    for (int i = 0; i < 4; i++) p.cpu_aff[i] = (uint32_t)i;
    p.gicd_base = HV_VIRT_GICD_BASE; p.gicd_size = 0x10000;
    p.gicr_base = HV_VIRT_GICR_BASE; p.gicr_size = 4ULL * 0x20000;
    p.uart_base = HV_VIRT_UART_BASE; p.uart_spi = 1;

    size_t n = linux_build_dtb(buf, cap, &p);
    CHECK(n > 0 && n <= cap, "dtb builds within budget, got %zu", n);

    dtb_t d;
    CHECK(n && dtb_open(&d, buf) == 0, "generated dtb has valid magic");
    if (n && dtb_open(&d, buf) == 0) {
        CHECK(d.version == 17, "dtb version 17, got %u", d.version);
        CHECK(d.total == n, "dtb totalsize matches return value");

        int cpus = 0;
        char bootargs[128] = {0};
        int rc = dtb_walk(&d, "cpu@", &cpus, "bootargs", bootargs, sizeof(bootargs));
        CHECK(rc == 0, "generated dtb is well-formed (rc=%d)", rc);
        CHECK(cpus == 4, "dtb should describe 4 cpus, found %d", cpus);
        CHECK(strcmp(bootargs, p.cmdline) == 0, "bootargs round-trip, got '%s'", bootargs);

        char model[32] = {0};
        dtb_walk(&d, NULL, NULL, "model", model, sizeof(model));
        CHECK(strcmp(model, "macos-hv-virt") == 0, "model is macos-hv-virt, got '%s'", model);

        // Key compatibles must be present for Linux to bind drivers.
        CHECK(blob_contains(buf, n, "arm,gic-v3"),      "gic-v3 compatible present");
        CHECK(blob_contains(buf, n, "arm,pl011"),       "pl011 compatible present");
        CHECK(blob_contains(buf, n, "arm,armv8-timer"), "armv8-timer compatible present");
        CHECK(blob_contains(buf, n, "arm,psci-1.0"),    "psci-1.0 compatible present");
        CHECK(blob_contains(buf, n, "fixed-clock"),     "apb-pclk fixed-clock present");
    }

    // Single-CPU tree, no initrd, and a NULL cmdline (defensive path).
    memset(&p.cpu_aff, 0, sizeof(p.cpu_aff));
    p.num_cpus = 1; p.initrd_start = p.initrd_end = 0; p.cmdline = NULL;
    n = linux_build_dtb(buf, cap, &p);
    CHECK(n > 0, "single-cpu / no-initrd / NULL-cmdline dtb builds, got %zu", n);
    if (n && dtb_open(&d, buf) == 0) {
        int cpus = 0;
        int rc = dtb_walk(&d, "cpu@", &cpus, NULL, NULL, 0);
        CHECK(rc == 0 && cpus == 1, "single-cpu dtb has exactly 1 cpu (rc=%d, cpus=%d)", rc, cpus);
    }

    // Absurdly small budget -> refuses (0), no overflow.
    n = linux_build_dtb(buf, 64, &p);
    CHECK(n == 0, "dtb must refuse a 64-byte budget, got %zu", n);

    free(buf);
}

// ===========================================================================
// linux_guest.c :: linux_load_guest  (arm64 boot protocol)
// ===========================================================================
static void test_load_guest(void) {
    GROUP("linux_guest.c Image loader");
    const uint64_t base = 0x80000000ULL;
    size_t big = 96ULL << 20;
    void *mem = malloc(big);
    char err[256];
    linux_layout_t lay;

    // 1) Valid modern Image loads at base+2MB, DTB placed & aligned.
    {
        const char *img = scratch("ut_ok.img");
        make_image(img, 0, 0x100000, 0, 1, 8192);
        int rc = linux_load_guest(mem, base, 64ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc == 0, "valid Image should load (rc=%d err='%s')", rc, err);
        if (rc == 0) {
            CHECK(lay.kernel_entry == base + 0x200000,
                  "kernel entry = base+2MB, got 0x%llx", (unsigned long long)lay.kernel_entry);
            CHECK((lay.dtb_addr & 0x1FFFFF) == 0, "dtb 2MB-aligned, got 0x%llx",
                  (unsigned long long)lay.dtb_addr);
            CHECK(lay.dtb_addr + 0x200000 <= base + (64ULL << 20), "dtb within RAM");
            CHECK(lay.dtb_max == 0x200000, "dtb budget 2MB, got 0x%llx",
                  (unsigned long long)lay.dtb_max);
        }
    }

    // 2) gzip-compressed vmlinuz is rejected with a helpful message.
    {
        const char *img = scratch("ut_gz.img");
        make_blob(img, 0x1f, 0x8b, 128);
        int rc = linux_load_guest(mem, base, 64ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "gzip"), "gzip kernel rejected (rc=%d err='%s')", rc, err);
    }

    // 3) Missing ARM64 magic.
    {
        const char *img = scratch("ut_bad.img");
        make_image(img, 0, 0x100000, 0, 0, 8192);  // good_magic=0
        int rc = linux_load_guest(mem, base, 64ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "magic"), "bad magic rejected (rc=%d err='%s')", rc, err);
    }

    // 4) Big-endian flag rejected.
    {
        const char *img = scratch("ut_be.img");
        make_image(img, 0, 0x100000, 1 /*flags bit0*/, 1, 8192);
        int rc = linux_load_guest(mem, base, 64ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "big-endian"), "BE kernel rejected (rc=%d err='%s')", rc, err);
    }

    // 5) File smaller than the 64-byte header.
    {
        const char *img = scratch("ut_short.img");
        make_blob(img, 0x00, 0x00, 8);
        int rc = linux_load_guest(mem, base, 64ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "too small"), "short file rejected (rc=%d err='%s')", rc, err);
    }

    // 6) Legacy header (image_size==0): text_offset assumed 0x80000, 64MB image.
    {
        const char *img = scratch("ut_legacy.img");
        make_image(img, 0, 0 /*image_size*/, 0, 1, 8192);
        int rc = linux_load_guest(mem, base, 96ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc == 0, "legacy image_size==0 header loads (rc=%d err='%s')", rc, err);
        if (rc == 0)
            CHECK(lay.kernel_entry == base + 0x200000 + 0x80000,
                  "legacy entry = base+2MB+0x80000, got 0x%llx",
                  (unsigned long long)lay.kernel_entry);
    }

    // 7) Kernel too big for the RAM window.
    {
        const char *img = scratch("ut_huge.img");
        make_image(img, 0, 0x08000000 /*128MB*/, 0, 1, 8192);
        int rc = linux_load_guest(mem, base, 64ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "RAM too small for kernel"),
              "oversized kernel rejected (rc=%d err='%s')", rc, err);
    }

    // 8) Valid kernel + initrd -> both placed, dtb after initrd.
    {
        const char *img = scratch("ut_k.img");
        const char *ird = scratch("ut_initrd.bin");
        make_image(img, 0, 0x100000, 0, 1, 8192);
        make_blob(ird, 0xAB, 0xCD, 4096);
        int rc = linux_load_guest(mem, base, 64ULL << 20, img, ird, &lay, err, sizeof(err));
        CHECK(rc == 0, "kernel+initrd loads (rc=%d err='%s')", rc, err);
        if (rc == 0) {
            CHECK(lay.initrd_start != 0, "initrd_start set");
            CHECK(lay.initrd_end - lay.initrd_start == 4096, "initrd size 4096, got %llu",
                  (unsigned long long)(lay.initrd_end - lay.initrd_start));
            CHECK(lay.dtb_addr >= lay.initrd_end, "dtb sits above the initrd");
        }
    }

    // 9) initrd cursor runs off the end of RAM (branch: cursor >= ram_end).
    {
        const char *img = scratch("ut_k2.img");
        const char *ird = scratch("ut_ird2.bin");
        make_image(img, 0, 0x100000, 0, 1, 8192);
        make_blob(ird, 1, 2, 4096);
        int rc = linux_load_guest(mem, base, 18ULL << 20, img, ird, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "initrd"),
              "initrd past RAM end rejected (rc=%d err='%s')", rc, err);
    }

    // 10) initrd itself does not fit in the room left (branch: read_file_into).
    {
        const char *img = scratch("ut_k3.img");
        const char *ird = scratch("ut_ird3.bin");
        make_image(img, 0, 0x100000, 0, 1, 8192);
        make_blob(ird, 1, 2, 8ULL << 20);          // 8MB initrd
        int rc = linux_load_guest(mem, base, 24ULL << 20, img, ird, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "does not fit"),
              "oversized initrd rejected (rc=%d err='%s')", rc, err);
    }

    // 11) No room for the device tree after the kernel.
    {
        const char *img = scratch("ut_k4.img");
        make_image(img, 0, 0x100000, 0, 1, 8192);
        int rc = linux_load_guest(mem, base, 20ULL << 20, img, NULL, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "device tree"),
              "no-room-for-dtb rejected (rc=%d err='%s')", rc, err);
    }

    // 12) Nonexistent kernel path.
    {
        int rc = linux_load_guest(mem, base, 64ULL << 20,
                                  scratch("ut_does_not_exist.img"), NULL, &lay, err, sizeof(err));
        CHECK(rc != 0 && strstr(err, "open"), "missing kernel rejected (rc=%d err='%s')", rc, err);
    }

    free(mem);
}

// ===========================================================================
// linux_guest.c :: PL011 UART model
// ===========================================================================
// PL011 register offsets (private to linux_guest.c, re-declared here for tests).
#define UART_DR   0x000
#define UART_FR   0x018
#define UART_IMSC 0x038
#define UART_RIS  0x03C
#define UART_MIS  0x040
#define UART_ICR  0x044

#define T_FR_TXFE (1u << 7)
#define T_FR_RXFE (1u << 4)
#define T_INT_RX  (1u << 4)
#define T_INT_RT  (1u << 6)

static void test_pl011(void) {
    GROUP("linux_guest.c PL011 UART");

    // Reset defaults.
    pl011_t u;
    int pipefd[2];
    CHECK(pipe(pipefd) == 0, "pipe() for TX capture");
    fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    pl011_init(&u, pipefd[1]);
    CHECK(u.cr == 0x300, "reset CR = 0x300 (TXE|RXE), got 0x%x", u.cr);
    CHECK(u.ifls == 0x12, "reset IFLS = 0x12, got 0x%x", u.ifls);
    CHECK(u.imsc == 0, "reset IMSC = 0");

    // Empty FIFO: RXFE set, no data, DR reads 0.
    CHECK((pl011_read(&u, UART_FR) & T_FR_RXFE) != 0, "empty FIFO reports RXFE");
    CHECK((pl011_read(&u, UART_FR) & T_FR_TXFE) != 0, "TX always empty (TXFE)");
    CHECK(pl011_read(&u, 0x000 /*DR*/) == 0, "DR on empty FIFO returns 0");
    CHECK(pl011_irq_level(&u) == 0, "no IRQ while FIFO empty");

    // Push, then read back in order; RXFE clears while data present.
    const uint8_t hi[] = { 'H', 'i' };
    pl011_rx_push(&u, hi, 2);
    CHECK((pl011_read(&u, UART_FR) & T_FR_RXFE) == 0, "RXFE clear with data queued");
    CHECK(pl011_read(&u, 0x000) == 'H', "DR pops 'H'");
    CHECK(pl011_read(&u, 0x000) == 'i', "DR pops 'i'");
    CHECK((pl011_read(&u, UART_FR) & T_FR_RXFE) != 0, "RXFE set again once drained");

    // RIS/MIS and interrupt masking.
    pl011_rx_push(&u, hi, 2);
    CHECK(pl011_read(&u, UART_RIS) == (T_INT_RX | T_INT_RT), "RIS shows RX+RT raw");
    CHECK(pl011_read(&u, UART_MIS) == 0, "MIS masked off (IMSC=0)");
    CHECK(pl011_irq_level(&u) == 0, "IRQ line low while masked");
    pl011_write(&u, UART_IMSC, T_INT_RX);
    CHECK((pl011_read(&u, UART_MIS) & T_INT_RX) != 0, "MIS asserts once RX unmasked");
    CHECK(pl011_irq_level(&u) == 1, "IRQ line high with data + RX unmasked");
    // Drain -> line drops.
    pl011_read(&u, 0x000); pl011_read(&u, 0x000);
    CHECK(pl011_irq_level(&u) == 0, "IRQ line drops when FIFO drained");

    // TX writes reach the backing fd.
    pl011_write(&u, 0x000 /*DR*/, 'Z');
    char c = 0;
    ssize_t r = read(pipefd[0], &c, 1);
    CHECK(r == 1 && c == 'Z', "DR write emits byte to out_fd (r=%zd c=0x%02x)", r, c);

    // ICR is a no-op in this model; unknown regs read 0.
    pl011_write(&u, UART_ICR, 0x7ff);              // must not fault
    CHECK(pl011_read(&u, 0x080) == 0, "unknown register reads 0");

    // AMBA PrimeCell identification registers.
    const struct { uint64_t off; uint64_t val; } id[] = {
        {0xFE0,0x11},{0xFE4,0x10},{0xFE8,0x14},{0xFEC,0x00},
        {0xFF0,0x0D},{0xFF4,0xF0},{0xFF8,0x05},{0xFFC,0xB1},
    };
    for (size_t i = 0; i < sizeof(id)/sizeof(id[0]); i++)
        CHECK(pl011_read(&u, id[i].off) == id[i].val,
              "PrimeCell ID @0x%llx == 0x%llx", (unsigned long long)id[i].off,
              (unsigned long long)id[i].val);

    close(pipefd[0]); close(pipefd[1]);

    // FIFO saturation: capacity is sizeof(rx)-1 = 8191 usable bytes.
    {
        pl011_t u2; int pf[2]; pipe(pf); pl011_init(&u2, pf[1]);
        uint8_t *big = malloc(9000);
        for (int i = 0; i < 9000; i++) big[i] = (uint8_t)i;
        pl011_rx_push(&u2, big, 9000);
        int got = 0;
        while (!(pl011_read(&u2, UART_FR) & T_FR_RXFE)) {
            (void)pl011_read(&u2, 0x000);
            if (++got > 10000) break;              // safety
        }
        CHECK(got == 8191, "RX FIFO holds exactly 8191 bytes, drained %d", got);
        free(big); close(pf[0]); close(pf[1]);
    }

    // Ring-buffer wrap: fill, drain, refill across the 8192 boundary.
    {
        pl011_t u3; int pf[2]; pipe(pf); pl011_init(&u3, pf[1]);
        uint8_t a[5000], b[5000];
        for (int i = 0; i < 5000; i++) { a[i] = (uint8_t)(i & 0xff); b[i] = (uint8_t)((i*7) & 0xff); }
        pl011_rx_push(&u3, a, 5000);
        int okA = 1;
        for (int i = 0; i < 5000; i++) if ((uint8_t)pl011_read(&u3, 0x000) != a[i]) { okA = 0; break; }
        CHECK(okA, "first 5000 bytes read back in order");
        pl011_rx_push(&u3, b, 5000);               // wraps past index 8192
        int okB = 1;
        for (int i = 0; i < 5000; i++) if ((uint8_t)pl011_read(&u3, 0x000) != b[i]) { okB = 0; break; }
        CHECK(okB, "second 5000 bytes survive the ring wrap in order");
        close(pf[0]); close(pf[1]);
    }
}

int main(int argc, char **argv) {
    if (argc > 1) g_scratch = argv[1];
    else { const char *t = getenv("TMPDIR"); if (t && *t) g_scratch = t; }

    printf("hv_project unit tests  (scratch: %s)\n", g_scratch);
    test_fdt();
    test_build_dtb();
    test_load_guest();
    test_pl011();

    printf("\n----------------------------------------\n");
    printf("unit tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
