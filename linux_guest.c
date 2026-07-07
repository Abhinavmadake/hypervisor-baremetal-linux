#include "linux_guest.h"
#include "fdt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// arm64 Image loading (Documentation/arm64/booting.rst)
// ---------------------------------------------------------------------------

#define ARM64_IMAGE_MAGIC 0x644d5241u   // "ARM\x64" at offset 0x38

typedef struct {
    uint32_t code0, code1;
    uint64_t text_offset;
    uint64_t image_size;    // effective image size incl. BSS, 0 on old kernels
    uint64_t flags;         // bit0: 1 = big-endian
    uint64_t res2, res3, res4;
    uint32_t magic;
    uint32_t res5;
} arm64_image_header_t;

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

static long read_file_into(void *dst, uint64_t room, const char *path,
                           char *err, size_t errlen) {
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errlen, "cannot open %s", path); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || (uint64_t)sz > room) {
        snprintf(err, errlen, "%s (%ld bytes) does not fit in guest RAM", path, sz);
        fclose(f);
        return -1;
    }
    if (fread(dst, 1, (size_t)sz, f) != (size_t)sz) {
        snprintf(err, errlen, "short read on %s", path);
        fclose(f);
        return -1;
    }
    fclose(f);
    return sz;
}

int linux_load_guest(void *host_mem, uint64_t phys_base, uint64_t ram_size,
                     const char *image_path, const char *initrd_path,
                     linux_layout_t *out, char *err, size_t errlen) {
    memset(out, 0, sizeof(*out));

    // Peek at the header before committing to a load address.
    arm64_image_header_t hdr;
    FILE *f = fopen(image_path, "rb");
    if (!f) { snprintf(err, errlen, "cannot open kernel %s", image_path); return -1; }
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        snprintf(err, errlen, "kernel %s too small for arm64 Image header", image_path);
        fclose(f);
        return -1;
    }
    fclose(f);

    if (((uint8_t *)&hdr)[0] == 0x1f && ((uint8_t *)&hdr)[1] == 0x8b) {
        snprintf(err, errlen, "kernel is gzip-compressed; run get_linux.sh (or gunzip it) to get a raw Image");
        return -1;
    }
    if (hdr.magic != ARM64_IMAGE_MAGIC) {
        snprintf(err, errlen, "kernel has no ARM64 Image magic (got 0x%08x at offset 0x38)", hdr.magic);
        return -1;
    }
    if (hdr.flags & 1) {
        snprintf(err, errlen, "big-endian kernels are not supported");
        return -1;
    }

    uint64_t text_offset = hdr.text_offset;
    uint64_t image_size  = hdr.image_size;
    if (image_size == 0) {          // pre-3.17 header: assume classic values
        text_offset = 0x80000;
        image_size  = 64ull << 20;
    }

    // The Image must sit text_offset bytes above a 2MB-aligned base.
    // phys_base is 2MB-aligned, keep the first 2MB clear of the kernel.
    uint64_t kernel_load = phys_base + 0x200000 + text_offset;
    uint64_t ram_end = phys_base + ram_size;

    if (kernel_load + image_size + 0x200000 > ram_end) {
        snprintf(err, errlen, "guest RAM too small for kernel (need > %llu MB)",
                 (unsigned long long)((kernel_load + image_size + 0x200000 - phys_base) >> 20));
        return -1;
    }

    long ksz = read_file_into((char *)host_mem + (kernel_load - phys_base),
                              ram_end - kernel_load, image_path, err, errlen);
    if (ksz < 0) return -1;

    uint64_t kernel_footprint = (uint64_t)ksz > image_size ? (uint64_t)ksz : image_size;
    uint64_t cursor = align_up(kernel_load + kernel_footprint + (16ull << 20), 0x200000);

    if (initrd_path && initrd_path[0]) {
        if (cursor >= ram_end) {
            snprintf(err, errlen, "guest RAM too small for initrd");
            return -1;
        }
        long isz = read_file_into((char *)host_mem + (cursor - phys_base),
                                  ram_end - cursor, initrd_path, err, errlen);
        if (isz < 0) return -1;
        out->initrd_start = cursor;
        out->initrd_end   = cursor + (uint64_t)isz;
        cursor = align_up(out->initrd_end, 0x200000);
    }

    if (cursor + 0x200000 > ram_end) {
        snprintf(err, errlen, "guest RAM too small for device tree (increase ram_mb)");
        return -1;
    }
    out->dtb_addr     = cursor;
    out->dtb_max      = 0x200000;
    out->kernel_entry = kernel_load;
    return 0;
}

// ---------------------------------------------------------------------------
// Device tree for the virtual platform
// ---------------------------------------------------------------------------

size_t linux_build_dtb(void *out, size_t max, const linux_dtb_params_t *p) {
    fdt_t f;
    fdt_init(&f);
    char name[64];

    fdt_begin_node(&f, "");
    fdt_prop_u32(&f, "#address-cells", 2);
    fdt_prop_u32(&f, "#size-cells", 2);
    fdt_prop_str(&f, "compatible", "linux,dummy-virt");
    fdt_prop_str(&f, "model", "macos-hv-virt");
    fdt_prop_u32(&f, "interrupt-parent", 1);

    fdt_begin_node(&f, "aliases");
    fdt_prop_str(&f, "serial0", "/pl011@9000000");
    fdt_end_node(&f);

    fdt_begin_node(&f, "chosen");
    fdt_prop_str(&f, "bootargs", p->cmdline ? p->cmdline : "");
    fdt_prop_str(&f, "stdout-path", "/pl011@9000000");
    if (p->initrd_start) {
        fdt_prop_u64(&f, "linux,initrd-start", p->initrd_start);
        fdt_prop_u64(&f, "linux,initrd-end", p->initrd_end);
    }
    fdt_end_node(&f);

    snprintf(name, sizeof(name), "memory@%llx", (unsigned long long)p->ram_base);
    fdt_begin_node(&f, name);
    fdt_prop_str(&f, "device_type", "memory");
    {
        uint32_t reg[4] = {
            (uint32_t)(p->ram_base >> 32), (uint32_t)p->ram_base,
            (uint32_t)(p->ram_size >> 32), (uint32_t)p->ram_size,
        };
        fdt_prop_cells(&f, "reg", 4, reg);
    }
    fdt_end_node(&f);

    fdt_begin_node(&f, "cpus");
    fdt_prop_u32(&f, "#address-cells", 1);
    fdt_prop_u32(&f, "#size-cells", 0);
    for (int i = 0; i < p->num_cpus; i++) {
        snprintf(name, sizeof(name), "cpu@%x", p->cpu_aff[i]);
        fdt_begin_node(&f, name);
        fdt_prop_str(&f, "device_type", "cpu");
        fdt_prop_str(&f, "compatible", "arm,armv8");
        fdt_prop_u32(&f, "reg", p->cpu_aff[i]);
        fdt_prop_str(&f, "enable-method", "psci");
        fdt_end_node(&f);
    }
    fdt_end_node(&f);

    fdt_begin_node(&f, "psci");
    {
        static const char compat[] = "arm,psci-1.0\0arm,psci-0.2";
        fdt_prop(&f, "compatible", compat, sizeof(compat));
    }
    fdt_prop_str(&f, "method", "hvc");
    fdt_end_node(&f);

    fdt_begin_node(&f, "timer");
    fdt_prop_str(&f, "compatible", "arm,armv8-timer");
    {
        // <secure phys, phys, virt, hyp> PPIs, level-high.
        uint32_t irqs[12] = { 1, 13, 4,  1, 14, 4,  1, 11, 4,  1, 10, 4 };
        fdt_prop_cells(&f, "interrupts", 12, irqs);
    }
    fdt_prop_empty(&f, "always-on");
    fdt_end_node(&f);

    fdt_begin_node(&f, "apb-pclk");
    fdt_prop_str(&f, "compatible", "fixed-clock");
    fdt_prop_u32(&f, "#clock-cells", 0);
    fdt_prop_u32(&f, "clock-frequency", 24000000);
    fdt_prop_str(&f, "clock-output-names", "clk24mhz");
    fdt_prop_u32(&f, "phandle", 2);
    fdt_end_node(&f);

    snprintf(name, sizeof(name), "intc@%llx", (unsigned long long)p->gicd_base);
    fdt_begin_node(&f, name);
    fdt_prop_str(&f, "compatible", "arm,gic-v3");
    fdt_prop_u32(&f, "#interrupt-cells", 3);
    fdt_prop_empty(&f, "interrupt-controller");
    {
        uint32_t reg[8] = {
            (uint32_t)(p->gicd_base >> 32), (uint32_t)p->gicd_base,
            (uint32_t)(p->gicd_size >> 32), (uint32_t)p->gicd_size,
            (uint32_t)(p->gicr_base >> 32), (uint32_t)p->gicr_base,
            (uint32_t)(p->gicr_size >> 32), (uint32_t)p->gicr_size,
        };
        fdt_prop_cells(&f, "reg", 8, reg);
    }
    fdt_prop_u32(&f, "phandle", 1);
    fdt_end_node(&f);

    fdt_begin_node(&f, "pl011@9000000");
    {
        static const char compat[] = "arm,pl011\0arm,primecell";
        fdt_prop(&f, "compatible", compat, sizeof(compat));
    }
    {
        uint32_t reg[4] = {
            (uint32_t)(p->uart_base >> 32), (uint32_t)p->uart_base,
            0, (uint32_t)HV_VIRT_UART_SIZE,
        };
        fdt_prop_cells(&f, "reg", 4, reg);
    }
    {
        uint32_t irq[3] = { 0, p->uart_spi, 4 };   // SPI, level-high
        fdt_prop_cells(&f, "interrupts", 3, irq);
    }
    {
        uint32_t clocks[2] = { 2, 2 };
        fdt_prop_cells(&f, "clocks", 2, clocks);
        static const char cn[] = "uartclk\0apb_pclk";
        fdt_prop(&f, "clock-names", cn, sizeof(cn));
    }
    fdt_prop_u32(&f, "arm,primecell-periphid", 0x00041011);
    fdt_end_node(&f);

    fdt_end_node(&f);   // root

    size_t sz = fdt_finish(&f, out, max);
    fdt_free(&f);
    return sz;
}

// ---------------------------------------------------------------------------
// PL011 UART model
// ---------------------------------------------------------------------------

#define UARTDR      0x000
#define UARTRSR     0x004
#define UARTFR      0x018
#define UARTILPR    0x020
#define UARTIBRD    0x024
#define UARTFBRD    0x028
#define UARTLCR_H   0x02C
#define UARTCR      0x030
#define UARTIFLS    0x034
#define UARTIMSC    0x038
#define UARTRIS     0x03C
#define UARTMIS     0x040
#define UARTICR     0x044
#define UARTDMACR   0x048

#define FR_TXFE     (1u << 7)
#define FR_RXFE     (1u << 4)
#define INT_RX      (1u << 4)
#define INT_RT      (1u << 6)

void pl011_init(pl011_t *u, int out_fd) {
    memset(u, 0, sizeof(*u));
    pthread_mutex_init(&u->mu, NULL);
    u->out_fd = out_fd;
    u->cr = 0x300;              // TXE | RXE
    u->ifls = 0x12;
}

static unsigned rx_count(pl011_t *u) {
    return (u->rtail - u->rhead) % sizeof(u->rx);
}

static uint32_t ris_locked(pl011_t *u) {
    return rx_count(u) ? (INT_RX | INT_RT) : 0;
}

void pl011_rx_push(pl011_t *u, const uint8_t *data, size_t len) {
    pthread_mutex_lock(&u->mu);
    for (size_t i = 0; i < len; i++) {
        if (rx_count(u) == sizeof(u->rx) - 1) break;   // full: drop input
        u->rx[u->rtail % sizeof(u->rx)] = data[i];
        u->rtail++;
    }
    pthread_mutex_unlock(&u->mu);
}

int pl011_irq_level(pl011_t *u) {
    pthread_mutex_lock(&u->mu);
    int level = (ris_locked(u) & u->imsc) != 0;
    pthread_mutex_unlock(&u->mu);
    return level;
}

uint64_t pl011_read(pl011_t *u, uint64_t off) {
    uint64_t v = 0;
    pthread_mutex_lock(&u->mu);
    switch (off) {
    case UARTDR:
        if (rx_count(u)) {
            v = u->rx[u->rhead % sizeof(u->rx)];
            u->rhead++;
        }
        break;
    case UARTFR:
        v = FR_TXFE | (rx_count(u) ? 0 : FR_RXFE);
        break;
    case UARTRIS:   v = ris_locked(u); break;
    case UARTMIS:   v = ris_locked(u) & u->imsc; break;
    case UARTIMSC:  v = u->imsc; break;
    case UARTCR:    v = u->cr; break;
    case UARTLCR_H: v = u->lcr_h; break;
    case UARTIBRD:  v = u->ibrd; break;
    case UARTFBRD:  v = u->fbrd; break;
    case UARTIFLS:  v = u->ifls; break;
    case UARTRSR: case UARTILPR: case UARTDMACR: v = 0; break;
    // AMBA PrimeCell identification registers (PL011 r1p5).
    case 0xFE0: v = 0x11; break;
    case 0xFE4: v = 0x10; break;
    case 0xFE8: v = 0x14; break;
    case 0xFEC: v = 0x00; break;
    case 0xFF0: v = 0x0D; break;
    case 0xFF4: v = 0xF0; break;
    case 0xFF8: v = 0x05; break;
    case 0xFFC: v = 0xB1; break;
    default: v = 0; break;
    }
    pthread_mutex_unlock(&u->mu);
    return v;
}

void pl011_write(pl011_t *u, uint64_t off, uint64_t val) {
    pthread_mutex_lock(&u->mu);
    switch (off) {
    case UARTDR: {
        uint8_t c = (uint8_t)val;
        ssize_t rc = write(u->out_fd, &c, 1);
        (void)rc;
        break;
    }
    case UARTIMSC:  u->imsc  = (uint32_t)val; break;
    case UARTCR:    u->cr    = (uint32_t)val; break;
    case UARTLCR_H: u->lcr_h = (uint32_t)val; break;
    case UARTIBRD:  u->ibrd  = (uint32_t)val; break;
    case UARTFBRD:  u->fbrd  = (uint32_t)val; break;
    case UARTIFLS:  u->ifls  = (uint32_t)val; break;
    case UARTICR:   break;   // our RIS derives from FIFO state; nothing latched
    default: break;
    }
    pthread_mutex_unlock(&u->mu);
}
