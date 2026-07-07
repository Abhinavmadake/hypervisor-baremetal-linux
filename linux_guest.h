#ifndef LINUX_GUEST_H
#define LINUX_GUEST_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

// ---------------------------------------------------------------------------
// Virtual platform layout for Linux guests ("hv-virt" machine).
// Everything lives below the RAM window (RAM starts at 0x80000000), in the
// same spots QEMU's virt machine uses, so any generic arm64 kernel works.
// ---------------------------------------------------------------------------
#define HV_VIRT_GICD_BASE   0x08000000ULL
#define HV_VIRT_GICR_BASE   0x080A0000ULL
#define HV_VIRT_UART_BASE   0x09000000ULL
#define HV_VIRT_UART_SIZE   0x1000ULL

// ---------------------------------------------------------------------------
// arm64 Linux boot image loading
// ---------------------------------------------------------------------------
typedef struct {
    uint64_t kernel_entry;   // guest PA of the kernel entry point
    uint64_t initrd_start;   // guest PA, 0 if no initrd
    uint64_t initrd_end;
    uint64_t dtb_addr;       // guest PA where the DTB must be placed
    uint64_t dtb_max;        // room reserved for the DTB
} linux_layout_t;

// Loads Image (and optional initrd) into host_mem, computing a layout that
// satisfies the arm64 boot protocol. Returns 0 on success; on failure writes
// a human-readable reason into err.
int linux_load_guest(void *host_mem, uint64_t phys_base, uint64_t ram_size,
                     const char *image_path, const char *initrd_path,
                     linux_layout_t *out, char *err, size_t errlen);

// ---------------------------------------------------------------------------
// Device tree
// ---------------------------------------------------------------------------
typedef struct {
    uint64_t ram_base, ram_size;
    const char *cmdline;
    uint64_t initrd_start, initrd_end;
    int      num_cpus;
    uint32_t cpu_aff[8];        // MPIDR affinity per vcpu (Aff2|Aff1|Aff0)
    uint64_t gicd_base;
    uint64_t gicd_size;
    uint64_t gicr_base;         // base of THIS VM's first redistributor
    uint64_t gicr_size;         // num_cpus * per-redistributor stride
    uint64_t uart_base;
    uint32_t uart_spi;          // SPI number (INTID - 32)
} linux_dtb_params_t;

size_t linux_build_dtb(void *out, size_t max, const linux_dtb_params_t *p);

// ---------------------------------------------------------------------------
// PL011 UART device model (interrupt-driven console).
// The daemon owns the GIC; it calls pl011_irq_level() after any operation
// and forwards the level to hv_gic_set_spi().
// ---------------------------------------------------------------------------
typedef struct {
    pthread_mutex_t mu;
    uint8_t  rx[8192];
    unsigned rhead, rtail;
    uint32_t imsc, cr, lcr_h, ibrd, fbrd, ifls;
    int      out_fd;             // client socket for TX
} pl011_t;

void     pl011_init(pl011_t *u, int out_fd);
void     pl011_rx_push(pl011_t *u, const uint8_t *data, size_t len);
int      pl011_irq_level(pl011_t *u);
// 32-bit register window access (offset within HV_VIRT_UART_SIZE).
uint64_t pl011_read(pl011_t *u, uint64_t off);
void     pl011_write(pl011_t *u, uint64_t off, uint64_t val);

#endif
