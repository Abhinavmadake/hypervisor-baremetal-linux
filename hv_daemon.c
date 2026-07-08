#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdatomic.h>
#include <time.h>
#include <signal.h>
#include <mach/mach_time.h>
#include <os/object.h>
#include <Hypervisor/Hypervisor.h>
#include "linux_guest.h"

#define SOCKET_PATH "/tmp/hv_daemon.sock"
#define MAX_CLIENTS 64
#define MAX_CORES 8

#if defined(__aarch64__)
#define VM_PHYS_BASE_START 0x80000000
#else
#define VM_PHYS_BASE_START 0x00000000
#endif

uint64_t next_phys_base = VM_PHYS_BASE_START;

// Forward declaration
typedef struct vcpu_thread_arg_t vcpu_thread_arg_t;

void *timer_irq_thread(void *arg);
pthread_mutex_t mem_mutex = PTHREAD_MUTEX_INITIALIZER;

// --------------------------------------------------------------------------
// Client -> daemon wire protocol. Exactly 800 bytes, no implicit padding:
// 3*256 path/cmdline bytes + 3*8 u64 + 2*4 u32.
// --------------------------------------------------------------------------
#define BOOT_MODE_FLAT  0
#define BOOT_MODE_LINUX 1

typedef struct {
    char payload_path[256];   // flat binary, or arm64 Linux Image
    char initrd_path[256];    // Linux only; empty = none
    char cmdline[256];        // Linux only; kernel command line
    uint64_t arg0;
    uint64_t arg1;
    uint64_t ram_mb;
    uint32_t num_cores;
    uint32_t boot_mode;
} wire_req_t;
_Static_assert(sizeof(wire_req_t) == 800, "wire protocol size drifted");

typedef struct {
    char payload_path[256];
    char initrd_path[256];
    char cmdline[256];
    uint64_t arg0;
    uint64_t arg1;
    uint64_t ram_mb; // Dynamically requested RAM limit
    int num_cores;
    int boot_mode;
    int client_id;
    int fd;

    // Internal Daemon State
    _Atomic int active_cores;
    uint64_t phys_base;
    uint64_t vm_mem_size_bytes; // Precomputed byte size
    void *host_mem;

    // Linux guest state
    pl011_t uart;
    uint32_t uart_intid;
    uint64_t vtimer_off;
    pthread_mutex_t vm_mu;      // guards cores[], cores_created, CPU_ON handoff
    pthread_cond_t vm_cv;
    int cores_created;
    _Atomic int vm_stop;
    vcpu_thread_arg_t *cores[MAX_CORES];
} client_req_t;

typedef struct vcpu_thread_arg_t {
    client_req_t *req;
    int core_id;
    char rx_char;
    int has_rx;
    int timer_pending;
    hv_vcpu_t vcpu;
    pthread_t timer_tid;
    int timer_active;
    _Atomic int timer_stop;

    // Linux guest state
    uint64_t mpidr_aff;         // affinity bits of this vcpu's MPIDR
    int parked;                 // secondary waiting for PSCI CPU_ON
    int cpu_on_pending;
    uint64_t cpu_on_entry, cpu_on_ctx;
    int vtimer_masked;          // we injected the vtimer IRQ, mask is set
} vcpu_thread_arg_t;

void *timer_irq_thread(void *arg) {
    vcpu_thread_arg_t *varg = (vcpu_thread_arg_t *)arg;
    while (!varg->timer_stop) {
        usleep(100000); // Fire every 100ms
        if (varg->timer_stop) break;
        varg->timer_pending = 1;
        hv_vcpus_exit(&varg->vcpu, 1);
    }
    return NULL;
}

// Dashboard Status Struct
typedef struct {
    int active;
    int client_id;
    int core_id;
    char payload_name[64];
    uint64_t phys_base;
    uint64_t mem_size_bytes;
    uint64_t used_mem_bytes;
    int exits_handled;
    char status[64];
    uint64_t busy_time_ns;
    uint64_t idle_time_ns;
    float cpu_usage_pct;
} client_stat_t;

client_stat_t active_clients[MAX_CLIENTS];
pthread_mutex_t stats_mutex = PTHREAD_MUTEX_INITIALIZER;

const char* get_basename(const char* path) {
    const char *base = strrchr(path, '/');
    return base ? base + 1 : path;
}

void update_status(int slot, const char* status) {
    pthread_mutex_lock(&stats_mutex);
    strncpy(active_clients[slot].status, status, sizeof(active_clients[slot].status)-1);
    pthread_mutex_unlock(&stats_mutex);
}

void make_bar(float pct, char *buf, int width) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int fill = (int)((pct / 100.0f) * width);
    buf[0] = '[';
    for (int i=0; i<width; i++) {
        if (i < fill) buf[1+i] = '#';
        else buf[1+i] = ' ';
    }
    buf[1+width] = ']';
    buf[2+width] = '\0';
}

void* monitor_thread(void* arg) {
    int tick = 0;
    while (1) {
        pthread_mutex_lock(&stats_mutex);

        if (tick % 10 == 0) {
            for (int i=0; i<MAX_CLIENTS; i++) {
                if (active_clients[i].active) {
                    uint64_t true_total_ns = 1000000000ULL; // 1 second interval
                    if (active_clients[i].idle_time_ns > true_total_ns) {
                        active_clients[i].idle_time_ns = true_total_ns;
                    }
                    uint64_t busy_ns = true_total_ns - active_clients[i].idle_time_ns;
                    active_clients[i].cpu_usage_pct = ((float)busy_ns * 100.0f) / (float)true_total_ns;

                    active_clients[i].busy_time_ns = 0;
                    active_clients[i].idle_time_ns = 0;
                }
            }
        }
        tick++;

        printf("\033[2J\033[H");
        printf("====================================================================================================\n");
        printf("                                   BARE-METAL HYPERVISOR MONITOR                                    \n");
        printf("====================================================================================================\n");

        int active_count = 0;
        uint64_t mem_used = 0;
        float total_cpu_pct = 0.0f;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (active_clients[i].active && strcmp(active_clients[i].status, "Terminated") != 0) {
                active_count++;
                total_cpu_pct += active_clients[i].cpu_usage_pct;
            }
            if (active_clients[i].active && active_clients[i].core_id == 0) mem_used += active_clients[i].mem_size_bytes;
        }

        uint64_t mem_total = 8192ULL * 1024ULL * 1024ULL; // 8GB Nominal Pool
        float mem_pct = ((float)mem_used / (float)mem_total) * 100.0f;
        char mem_bar[24]; make_bar(mem_pct, mem_bar, 20);

        float host_cpu = active_count > 0 ? (total_cpu_pct / active_count) : 0.0f;
        char cpu_bar[24]; make_bar(host_cpu, cpu_bar, 20);

        printf("  Active VCPUs: %-5d       RAM Provisioned: %llu MB / 8192 MB\n", active_count, (unsigned long long)(mem_used / (1024*1024)));
        printf("  Overall CPU: %s %5.1f%%   Overall RAM: %s %5.1f%%\n", cpu_bar, host_cpu, mem_bar, mem_pct);
        printf("-----------------------------------------------------------------------------------------------------------------------\n");
        printf(" Client | Core | Payload          | CPU Usage             | RAM Usage                   | Exits | Status \n");
        printf("-----------------------------------------------------------------------------------------------------------------------\n");

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (active_clients[i].active) {
                char vcpu_bar[16]; make_bar(active_clients[i].cpu_usage_pct, vcpu_bar, 10);
                float vm_ram_pct = active_clients[i].mem_size_bytes > 0 ? ((float)active_clients[i].used_mem_bytes / (float)active_clients[i].mem_size_bytes) * 100.0f : 0;
                char ram_bar[16]; make_bar(vm_ram_pct, ram_bar, 10);
                printf(" %-6d | %-4d | %-16s | %s %5.1f%% | %s %4llu/%4llu MB | %-5d | %-10s\n",
                       active_clients[i].client_id,
                       active_clients[i].core_id,
                       active_clients[i].payload_name,
                       vcpu_bar, active_clients[i].cpu_usage_pct,
                       ram_bar, (unsigned long long)(active_clients[i].used_mem_bytes / (1024*1024)),
                       (unsigned long long)(active_clients[i].mem_size_bytes / (1024*1024)),
                       active_clients[i].exits_handled,
                       active_clients[i].status);
            }
        }
        printf("=======================================================================================================================\n");
        pthread_mutex_unlock(&stats_mutex);
        usleep(100000); // 100ms refresh rate
    }
    return NULL;
}

// --------------------------------------------------------------------------
// GICv3 (in-kernel, macOS 15+). One instance per daemon process, created
// before any vCPU exists. Legacy flat-binary guests never touch it.
// --------------------------------------------------------------------------
static int gic_ok = 0;
static uint64_t gicd_size_g = 0x10000;
static uint64_t gicr_stride_g = 0x20000;
static uint32_t gic_spi_base = 32;
static _Atomic uint64_t g_vcpu_seq = 0;

static void gic_init(void) {
    hv_gic_config_t cfg = hv_gic_config_create();
    if (!cfg) { printf("[Daemon] GIC config unavailable; Linux guests disabled.\n"); return; }
    hv_gic_config_set_distributor_base(cfg, HV_VIRT_GICD_BASE);
    hv_gic_config_set_redistributor_base(cfg, HV_VIRT_GICR_BASE);
    hv_return_t r = hv_gic_create(cfg);
    os_release(cfg);
    if (r != HV_SUCCESS) {
        printf("[Daemon] hv_gic_create failed (0x%x); Linux guests disabled.\n", r);
        return;
    }
    size_t sz = 0;
    if (hv_gic_get_distributor_size(&sz) == HV_SUCCESS && sz) gicd_size_g = sz;
    sz = 0;
    if (hv_gic_get_redistributor_size(&sz) == HV_SUCCESS && sz) gicr_stride_g = sz;
    uint32_t sb = 0, sc = 0;
    if (hv_gic_get_spi_interrupt_range(&sb, &sc) == HV_SUCCESS && sc) gic_spi_base = sb;
    gic_ok = 1;
    printf("[Daemon] GICv3 ready: GICD@0x%llx (%llu KB), GICR@0x%llx (stride %llu KB), SPIs from %u\n",
           (unsigned long long)HV_VIRT_GICD_BASE, (unsigned long long)(gicd_size_g >> 10),
           (unsigned long long)HV_VIRT_GICR_BASE, (unsigned long long)(gicr_stride_g >> 10), gic_spi_base);
}

// Every vcpu in the process needs a unique MPIDR affinity for the GIC.
// Aff0 is capped at 15 for GICv3 SGI targeting, so spill into Aff1.
static uint64_t assign_mpidr(hv_vcpu_t vcpu) {
    uint64_t seq = atomic_fetch_add(&g_vcpu_seq, 1);
    uint64_t aff = (seq & 0xf) | (((seq >> 4) & 0xff) << 8);
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MPIDR_EL1, (1ULL << 31) | aff);
    return aff;
}

static uint64_t cntfrq_ticks_per_sec(void) {
    static uint64_t freq = 0;
    if (!freq) freq = __builtin_arm_rsr64("CNTFRQ_EL0");
    if (!freq) freq = 24000000;
    return freq;
}

static void advance_pc(hv_vcpu_t vcpu) {
    uint64_t pc = 0;
    hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
    hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4);
}

// Stop every vcpu of one VM: sets the flag, wakes parked secondaries, and
// kicks the running ones out of hv_vcpu_run.
static void stop_vm(client_req_t *req) {
    req->vm_stop = 1;
    pthread_mutex_lock(&req->vm_mu);
    pthread_cond_broadcast(&req->vm_cv);
    for (int i = 0; i < req->num_cores; i++) {
        if (req->cores[i]) hv_vcpus_exit(&req->cores[i]->vcpu, 1);
    }
    pthread_mutex_unlock(&req->vm_mu);
}

// --------------------------------------------------------------------------
// PSCI 1.1 over HVC (SMCCC). Linux boots secondaries and powers off with it.
// --------------------------------------------------------------------------
#define PSCI_RET_NOT_SUPPORTED  ((uint64_t)-1)
#define PSCI_RET_INVALID_PARAMS ((uint64_t)-2)
#define PSCI_RET_DENIED         ((uint64_t)-3)
#define PSCI_RET_ALREADY_ON     ((uint64_t)-4)

static uint64_t psci_cpu_on(client_req_t *req, uint64_t target, uint64_t entry, uint64_t ctx) {
    uint64_t aff = target & 0xff00ffffffULL;
    uint64_t ret = PSCI_RET_INVALID_PARAMS;
    pthread_mutex_lock(&req->vm_mu);
    for (int i = 0; i < req->num_cores; i++) {
        vcpu_thread_arg_t *c = req->cores[i];
        if (!c || c->mpidr_aff != aff) continue;
        if (!c->parked) { ret = PSCI_RET_ALREADY_ON; break; }
        c->cpu_on_entry = entry;
        c->cpu_on_ctx = ctx;
        c->cpu_on_pending = 1;
        pthread_cond_broadcast(&req->vm_cv);
        ret = 0;
        break;
    }
    pthread_mutex_unlock(&req->vm_mu);
    return ret;
}

static void handle_smccc(client_req_t *req, hv_vcpu_t vcpu) {
    uint64_t fn = 0, a1 = 0, a2 = 0, a3 = 0;
    hv_vcpu_get_reg(vcpu, HV_REG_X0, &fn);
    hv_vcpu_get_reg(vcpu, HV_REG_X1, &a1);
    hv_vcpu_get_reg(vcpu, HV_REG_X2, &a2);
    hv_vcpu_get_reg(vcpu, HV_REG_X3, &a3);

    uint64_t ret = PSCI_RET_NOT_SUPPORTED;
    switch ((uint32_t)fn) {
    case 0x84000000:            // PSCI_VERSION
        ret = 0x10001;          // v1.1
        break;
    case 0x8400000A: {          // PSCI_FEATURES
        uint32_t q = (uint32_t)a1;
        ret = (q == 0x84000000 || q == 0x84000006 || q == 0x84000008 ||
               q == 0x84000009 || q == 0x8400000A || q == 0xC4000003)
              ? 0 : PSCI_RET_NOT_SUPPORTED;
        break;
    }
    case 0x84000006:            // MIGRATE_INFO_TYPE: no trusted OS
        ret = 2;
        break;
    case 0x84000008:            // SYSTEM_OFF
        dprintf(req->fd, "\r\n[VM-%d] Guest powered off.\r\n", req->client_id);
        stop_vm(req);
        ret = 0;
        break;
    case 0x84000009:            // SYSTEM_RESET (treated as power-off)
        dprintf(req->fd, "\r\n[VM-%d] Guest requested reset; shutting VM down.\r\n", req->client_id);
        stop_vm(req);
        ret = 0;
        break;
    case 0xC4000003:            // CPU_ON (SMC64)
        ret = psci_cpu_on(req, a1, a2, a3);
        break;
    case 0x84000002:            // CPU_OFF
        ret = PSCI_RET_DENIED;
        break;
    default:
        break;                  // unknown SMCCC/vendor probe -> NOT_SUPPORTED
    }
    hv_vcpu_set_reg(vcpu, HV_REG_X0, ret);
}

// --------------------------------------------------------------------------
// Linux guest vcpu support
// --------------------------------------------------------------------------

// True while the guest's virtual timer condition is still met (IRQ being
// handled); once the guest reprograms or masks it, we can unmask the vtimer.
static int vtimer_condition_met(client_req_t *req, hv_vcpu_t vcpu) {
    uint64_t ctl = 0, cval = 0;
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_CNTV_CTL_EL0, &ctl);
    if (!(ctl & 1) || (ctl & 2)) return 0;     // disabled or masked by guest
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_CNTV_CVAL_EL0, &cval);
    uint64_t now = mach_absolute_time() - req->vtimer_off;
    return now >= cval;
}

// WFI: sleep until the guest's next timer deadline (capped) so an idle VM
// doesn't burn a host core. UART RX and vtimer expiry both end the nap early
// enough (1ms cap) to feel interactive.
static uint64_t wfi_sleep(client_req_t *req, hv_vcpu_t vcpu) {
    uint64_t sleep_us = 1000;
    uint64_t ctl = 0, cval = 0;
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_CNTV_CTL_EL0, &ctl);
    if ((ctl & 1) && !(ctl & 2)) {
        hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_CNTV_CVAL_EL0, &cval);
        uint64_t now = mach_absolute_time() - req->vtimer_off;
        if (cval <= now) return 0;             // deadline already due
        uint64_t dt = cval - now;
        uint64_t freq = cntfrq_ticks_per_sec();
        if (dt < freq) {                        // < 1s out: compute exactly
            uint64_t us = dt * 1000000ull / freq;
            if (us < sleep_us) sleep_us = us;
        }
    }
    if (sleep_us) usleep((useconds_t)sleep_us);
    return sleep_us * 1000ull;
}

// Reads client keystrokes into the PL011 RX FIFO (interrupt-driven console),
// doubles as a watchdog that keeps vtimer unmasking prompt, and tears the VM
// down when the client disconnects.
static void *linux_rx_thread(void *arg) {
    client_req_t *req = (client_req_t *)arg;
    struct timeval tv = { 0, 100000 };          // 100ms: watchdog cadence
    setsockopt(req->fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));

    uint8_t buf[512];
    while (!req->vm_stop) {
        ssize_t n = recv(req->fd, buf, sizeof(buf), 0);
        if (n > 0) {
            pl011_rx_push(&req->uart, buf, (size_t)n);
            hv_gic_set_spi(req->uart_intid, pl011_irq_level(&req->uart));
            pthread_mutex_lock(&req->vm_mu);
            for (int i = 0; i < req->num_cores; i++) {
                if (req->cores[i] && !req->cores[i]->parked)
                    hv_vcpus_exit(&req->cores[i]->vcpu, 1);
            }
            pthread_mutex_unlock(&req->vm_mu);
        } else if (n == 0) {                    // client hung up
            stop_vm(req);
            break;
        } else {
            // Timeout tick: nudge any vcpu waiting on a masked vtimer so its
            // run loop re-evaluates the unmask condition even if the guest
            // is compute-bound and exiting rarely.
            pthread_mutex_lock(&req->vm_mu);
            for (int i = 0; i < req->num_cores; i++) {
                if (req->cores[i] && req->cores[i]->vtimer_masked)
                    hv_vcpus_exit(&req->cores[i]->vcpu, 1);
            }
            pthread_mutex_unlock(&req->vm_mu);
        }
    }

    int remaining = atomic_fetch_sub(&req->active_cores, 1) - 1;
    if (remaining == 0) {
        hv_vm_unmap(req->phys_base, req->vm_mem_size_bytes);
        free(req->host_mem);
        close(req->fd);
        pthread_mutex_destroy(&req->vm_mu);
        pthread_cond_destroy(&req->vm_cv);
        free(req);
    }
    return NULL;
}

static void dump_guest_state(client_req_t *req, vcpu_thread_arg_t *varg,
                             hv_vcpu_t vcpu, uint64_t syndrome, const char *why) {
    uint64_t pc = 0, far = 0, elr = 0, sp1 = 0;
    hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &elr);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL1, &sp1);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &far);
    dprintf(req->fd, "\r\n[VCPU-%d:%d] FATAL: %s  syndrome=0x%llx PC=0x%llx\r\n",
            req->client_id, varg->core_id, why,
            (unsigned long long)syndrome, (unsigned long long)pc);
    dprintf(req->fd, "  ELR_EL1=0x%llx SP_EL1=0x%llx FAR_EL1=0x%llx\r\n",
            (unsigned long long)elr, (unsigned long long)sp1, (unsigned long long)far);
    for (int i = 0; i < 8; i += 2) {
        uint64_t a = 0, b = 0;
        hv_vcpu_get_reg(vcpu, HV_REG_X0 + i, &a);
        hv_vcpu_get_reg(vcpu, HV_REG_X0 + i + 1, &b);
        dprintf(req->fd, "  X%-2d=0x%-16llx X%-2d=0x%llx\r\n", i, (unsigned long long)a,
                i + 1, (unsigned long long)b);
    }
}

void* linux_vcpu_thread(void* arg) {
    vcpu_thread_arg_t *varg = (vcpu_thread_arg_t *)arg;
    client_req_t *req = varg->req;
    int client_id = req->client_id;
    int core_id = varg->core_id;
    int fd = req->fd;

    // Claim a dashboard slot
    int slot = -1;
    pthread_mutex_lock(&stats_mutex);
    for (int i=0; i<MAX_CLIENTS; i++) {
        if (!active_clients[i].active) {
            slot = i;
            active_clients[i].active = 1;
            active_clients[i].client_id = client_id;
            active_clients[i].core_id = core_id;
            snprintf(active_clients[i].payload_name, 64, "linux:%s", get_basename(req->payload_path));
            active_clients[i].phys_base = req->phys_base;
            active_clients[i].mem_size_bytes = req->vm_mem_size_bytes;
            active_clients[i].used_mem_bytes = 0;
            active_clients[i].exits_handled = 0;
            active_clients[i].busy_time_ns = 0;
            active_clients[i].idle_time_ns = 0;
            active_clients[i].cpu_usage_pct = 0.0f;
            strncpy(active_clients[i].status, "Linux boot", 63);
            break;
        }
    }
    pthread_mutex_unlock(&stats_mutex);
    if (slot == -1) {
        dprintf(fd, "[VCPU-%d:%d] Server full.\n", client_id, core_id);
        stop_vm(req);
        goto cleanup;
    }

    // Create vcpus strictly in core_id order: HVF hands out redistributor
    // frames in creation order, and the DTB wants one contiguous region.
    pthread_mutex_lock(&req->vm_mu);
    while (req->cores_created != core_id && !req->vm_stop)
        pthread_cond_wait(&req->vm_cv, &req->vm_mu);
    pthread_mutex_unlock(&req->vm_mu);
    if (req->vm_stop) goto cleanup_noslot;

    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *vcpu_exit = NULL;
    if (hv_vcpu_create(&vcpu, &vcpu_exit, NULL) != HV_SUCCESS) {
        dprintf(fd, "[VCPU-%d:%d] Failed to create vCPU.\n", client_id, core_id);
        update_status(slot, "VCPU Create Failed");
        stop_vm(req);
        goto cleanup;
    }
    varg->vcpu = vcpu;
    varg->mpidr_aff = assign_mpidr(vcpu);
    hv_vcpu_set_vtimer_offset(vcpu, req->vtimer_off);

    // Publish ourselves; core 0 waits for the full topology since the DTB
    // needs every vcpu's MPIDR and redistributor address.
    pthread_mutex_lock(&req->vm_mu);
    req->cores[core_id] = varg;
    req->cores_created++;
    varg->parked = (core_id != 0);
    pthread_cond_broadcast(&req->vm_cv);
    if (core_id == 0) {
        while (req->cores_created < req->num_cores && !req->vm_stop)
            pthread_cond_wait(&req->vm_cv, &req->vm_mu);
    }
    pthread_mutex_unlock(&req->vm_mu);
    if (req->vm_stop) goto teardown;

    if (core_id == 0) {
        char err[256];
        linux_layout_t lay;
        if (linux_load_guest(req->host_mem, req->phys_base, req->vm_mem_size_bytes,
                             req->payload_path, req->initrd_path, &lay, err, sizeof(err)) != 0) {
            dprintf(fd, "[VM-%d] Linux load failed: %s\r\n", client_id, err);
            update_status(slot, "Load failed");
            stop_vm(req);
            goto teardown;
        }

        // Snapshot the topology under vm_mu rather than walking req->cores[]
        // directly: a secondary that saw vm_stop (a client hangup during load,
        // say) unpublishes itself and exits, and the entry goes away with it.
        hv_vcpu_t core_vcpu[MAX_CORES];
        uint64_t core_aff[MAX_CORES];
        int topology_ok = 1;
        pthread_mutex_lock(&req->vm_mu);
        for (int i = 0; i < req->num_cores; i++) {
            if (!req->cores[i]) { topology_ok = 0; break; }
            core_vcpu[i] = req->cores[i]->vcpu;
            core_aff[i] = req->cores[i]->mpidr_aff;
        }
        pthread_mutex_unlock(&req->vm_mu);
        if (!topology_ok) {
            update_status(slot, "Core lost");
            stop_vm(req);
            goto teardown;
        }

        // Redistributors of consecutively created vcpus are consecutive
        // frames; verify and describe them as one region in the DTB.
        linux_dtb_params_t p;
        memset(&p, 0, sizeof(p));
        uint64_t rbase0 = 0;
        hv_gic_get_redistributor_base(vcpu, &rbase0);
        for (int i = 0; i < req->num_cores; i++) {
            uint64_t rb = 0;
            hv_gic_get_redistributor_base(core_vcpu[i], &rb);
            if (rb != rbase0 + (uint64_t)i * gicr_stride_g) {
                dprintf(fd, "[VM-%d] Non-contiguous GIC redistributors "
                        "(boot the Linux VM on a freshly started daemon).\r\n", client_id);
                update_status(slot, "GICR layout");
                stop_vm(req);
                goto teardown;
            }
            p.cpu_aff[i] = (uint32_t)core_aff[i];
        }

        p.ram_base = req->phys_base;
        p.ram_size = req->vm_mem_size_bytes;
        p.cmdline = req->cmdline;
        p.initrd_start = lay.initrd_start;
        p.initrd_end = lay.initrd_end;
        p.num_cpus = req->num_cores;
        p.gicd_base = HV_VIRT_GICD_BASE;
        p.gicd_size = gicd_size_g;
        p.gicr_base = rbase0;
        p.gicr_size = (uint64_t)req->num_cores * gicr_stride_g;
        p.uart_base = HV_VIRT_UART_BASE;
        p.uart_spi = req->uart_intid - 32;

        size_t dtb_size = linux_build_dtb((char *)req->host_mem + (lay.dtb_addr - req->phys_base),
                                          lay.dtb_max, &p);
        if (!dtb_size) {
            dprintf(fd, "[VM-%d] Failed to build device tree.\r\n", client_id);
            stop_vm(req);
            goto teardown;
        }

        dprintf(fd, "[VM-%d] Linux boot: %d vcpu(s), %llu MB RAM\r\n"
                    "        kernel 0x%llx  dtb 0x%llx (%zu bytes)  initrd 0x%llx-0x%llx\r\n"
                    "        cmdline: %s\r\n\r\n",
                client_id, req->num_cores, (unsigned long long)req->ram_mb,
                (unsigned long long)lay.kernel_entry,
                (unsigned long long)lay.dtb_addr, dtb_size,
                (unsigned long long)lay.initrd_start, (unsigned long long)lay.initrd_end,
                req->cmdline);

        // arm64 boot protocol: x0 = DTB, x1-x3 = 0, EL1h with DAIF masked.
        hv_vcpu_set_reg(vcpu, HV_REG_PC, lay.kernel_entry);
        hv_vcpu_set_reg(vcpu, HV_REG_X0, lay.dtb_addr);
        hv_vcpu_set_reg(vcpu, HV_REG_X1, 0);
        hv_vcpu_set_reg(vcpu, HV_REG_X2, 0);
        hv_vcpu_set_reg(vcpu, HV_REG_X3, 0);
        hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3c5);
        hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, req->phys_base + 0x200000);
        update_status(slot, "Linux EL1");
    } else {
        // Secondary: park until PSCI CPU_ON provides an entry point.
        update_status(slot, "Parked");
        pthread_mutex_lock(&req->vm_mu);
        while (!varg->cpu_on_pending && !req->vm_stop)
            pthread_cond_wait(&req->vm_cv, &req->vm_mu);
        varg->parked = 0;
        pthread_mutex_unlock(&req->vm_mu);
        if (req->vm_stop) goto teardown;
        hv_vcpu_set_reg(vcpu, HV_REG_PC, varg->cpu_on_entry);
        hv_vcpu_set_reg(vcpu, HV_REG_X0, varg->cpu_on_ctx);
        hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3c5);
        hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, req->phys_base + 0x200000);
        update_status(slot, "Linux SMP");
    }

    struct timespec start_run, end_run;
    while (!req->vm_stop) {
        if (varg->vtimer_masked && !vtimer_condition_met(req, vcpu)) {
            hv_vcpu_set_vtimer_mask(vcpu, false);
            varg->vtimer_masked = 0;
        }

        clock_gettime(CLOCK_MONOTONIC, &start_run);
        hv_return_t ret = hv_vcpu_run(vcpu);
        clock_gettime(CLOCK_MONOTONIC, &end_run);
        uint64_t run_ns = (end_run.tv_sec - start_run.tv_sec) * 1000000000ULL + (end_run.tv_nsec - start_run.tv_nsec);
        pthread_mutex_lock(&stats_mutex);
        active_clients[slot].busy_time_ns += run_ns;
        active_clients[slot].exits_handled++;
        pthread_mutex_unlock(&stats_mutex);

        if (ret != HV_SUCCESS) {
            dprintf(fd, "\r\n[VCPU-%d:%d] hv_vcpu_run failed (0x%x)\r\n", client_id, core_id, ret);
            stop_vm(req);
            break;
        }

        if (vcpu_exit->reason == HV_EXIT_REASON_CANCELED) {
            continue;
        } else if (vcpu_exit->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
            // Fire the virtual timer PPI (INTID 27) through the GIC. The
            // vtimer stays masked until the guest quiesces the timer.
            hv_gic_set_redistributor_reg(vcpu, HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0, 1u << 27);
            varg->vtimer_masked = 1;
            continue;
        } else if (vcpu_exit->reason == HV_EXIT_REASON_EXCEPTION) {
            uint64_t syndrome = vcpu_exit->exception.syndrome;
            uint32_t ec = (syndrome >> 26) & 0x3f;

            if (ec == 0x16) {                       // HVC (PC already past it)
                uint32_t imm = syndrome & 0xffff;
                if (imm == 0) {
                    handle_smccc(req, vcpu);        // PSCI/SMCCC
                } // non-zero imm16: not part of the Linux ABI; ignore
            } else if (ec == 0x01) {                // WFI/WFE trap
                advance_pc(vcpu);
                if (!(syndrome & 1)) {              // WFI only
                    uint64_t idle_ns = wfi_sleep(req, vcpu);
                    if (idle_ns) {
                        pthread_mutex_lock(&stats_mutex);
                        active_clients[slot].idle_time_ns += idle_ns;
                        pthread_mutex_unlock(&stats_mutex);
                    }
                }
            } else if (ec == 0x18) {                // trapped MSR/MRS: RAZ/WI
                if (syndrome & 1) {                 // read
                    uint32_t rt = (syndrome >> 5) & 0x1f;
                    if (rt != 31) hv_vcpu_set_reg(vcpu, HV_REG_X0 + rt, 0);
                }
                advance_pc(vcpu);
            } else if (ec == 0x24) {                // data abort (MMIO)
                uint64_t pa = vcpu_exit->exception.physical_address;
                if (pa >= HV_VIRT_UART_BASE && pa < HV_VIRT_UART_BASE + HV_VIRT_UART_SIZE) {
                    int is_write = (syndrome >> 6) & 1;
                    uint32_t srt = (syndrome >> 16) & 0x1f;
                    uint64_t off = pa - HV_VIRT_UART_BASE;
                    if (is_write) {
                        uint64_t val = 0;
                        if (srt != 31) hv_vcpu_get_reg(vcpu, HV_REG_X0 + srt, &val);
                        pl011_write(&req->uart, off, val);
                    } else {
                        uint64_t val = pl011_read(&req->uart, off);
                        if (srt != 31) hv_vcpu_set_reg(vcpu, HV_REG_X0 + srt, val);
                    }
                    hv_gic_set_spi(req->uart_intid, pl011_irq_level(&req->uart));
                    advance_pc(vcpu);
                } else {
                    dump_guest_state(req, varg, vcpu, syndrome, "unhandled data abort");
                    dprintf(fd, "  fault PA=0x%llx\r\n", (unsigned long long)pa);
                    update_status(slot, "Data Abort");
                    stop_vm(req);
                    break;
                }
            } else {
                char why[64];
                snprintf(why, sizeof(why), "unhandled exception EC=0x%x", ec);
                dump_guest_state(req, varg, vcpu, syndrome, why);
                update_status(slot, "Exception");
                stop_vm(req);
                break;
            }
        } else {
            dprintf(fd, "\r\n[VCPU-%d:%d] Unhandled exit reason %d\r\n", client_id, core_id, vcpu_exit->reason);
            stop_vm(req);
            break;
        }
    }

teardown:
    if (slot >= 0) update_status(slot, "Terminated");
    // Unpublish before destroying the vcpu. stop_vm(), the RX-arrival kick, the
    // vtimer watchdog and psci_cpu_on() all walk req->cores[] under vm_mu; a
    // stale entry would hand them a destroyed hv_vcpu_t, then freed memory.
    pthread_mutex_lock(&req->vm_mu);
    req->cores[core_id] = NULL;
    pthread_mutex_unlock(&req->vm_mu);
    hv_vcpu_destroy(vcpu);
    goto cleanup;

cleanup_noslot:
    if (slot >= 0) update_status(slot, "Terminated");

cleanup:
    free(varg);
    int remaining = atomic_fetch_sub(&req->active_cores, 1) - 1;
    if (remaining == 0) {
        dprintf(req->fd, "\r\n[Daemon] Linux VM torn down, %llu MB freed.\r\n", (unsigned long long)req->ram_mb);
        hv_vm_unmap(req->phys_base, req->vm_mem_size_bytes);
        free(req->host_mem);
        close(req->fd);
        pthread_mutex_destroy(&req->vm_mu);
        pthread_cond_destroy(&req->vm_cv);
        free(req);
    }
    return NULL;
}

void* vcpu_thread(void* arg) {
    vcpu_thread_arg_t *varg = (vcpu_thread_arg_t *)arg;
    client_req_t *req = varg->req;
    int client_id = req->client_id;
    int core_id = varg->core_id;
    int fd = req->fd;
    uint64_t phys_base = req->phys_base;
    uint64_t vm_mem_size_bytes = req->vm_mem_size_bytes;

    // Find a slot in the dashboard
    int slot = -1;
    pthread_mutex_lock(&stats_mutex);
    for (int i=0; i<MAX_CLIENTS; i++) {
        if (!active_clients[i].active) {
            slot = i;
            active_clients[i].active = 1;
            active_clients[i].client_id = client_id;
            active_clients[i].core_id = core_id;
            strncpy(active_clients[i].payload_name, get_basename(req->payload_path), 63);
            active_clients[i].payload_name[63] = '\0';
            active_clients[i].phys_base = phys_base;
            active_clients[i].mem_size_bytes = vm_mem_size_bytes;
            active_clients[i].used_mem_bytes = 0;
            active_clients[i].exits_handled = 0;
            active_clients[i].busy_time_ns = 0;
            active_clients[i].idle_time_ns = 0;
            active_clients[i].cpu_usage_pct = 0.0f;
            strncpy(active_clients[i].status, "Initializing", 63);
            break;
        }
    }
    pthread_mutex_unlock(&stats_mutex);

    if (slot == -1) {
        dprintf(fd, "[VCPU-%d:%d] Server full.\n", client_id, core_id);
        goto cleanup;
    }

    update_status(slot, "Creating VCPU");
    hv_vcpu_t vcpu;
#if defined(__aarch64__)
    hv_vcpu_exit_t *vcpu_exit = NULL;
    hv_return_t ret = hv_vcpu_create(&vcpu, &vcpu_exit, NULL);
    varg->vcpu = vcpu;
#else
    hv_return_t ret = hv_vcpu_create(&vcpu, HV_VCPU_DEFAULT);
    varg->vcpu = vcpu;
#endif
    if (ret != HV_SUCCESS) {
        dprintf(fd, "[VCPU-%d:%d] Failed to create vCPU.\n", client_id, core_id);
        update_status(slot, "VCPU Create Failed");
        goto cleanup;
    }

#if defined(__aarch64__)
    // Keep GIC affinity bookkeeping consistent even for flat-binary guests.
    varg->mpidr_aff = assign_mpidr(vcpu);

    hv_vcpu_set_reg(vcpu, HV_REG_PC, phys_base);

    // INJECT CORE ID INTO x0
    hv_vcpu_set_reg(vcpu, HV_REG_X0, core_id);

    // Inject custom args into x1 and x2
    hv_vcpu_set_reg(vcpu, HV_REG_X1, req->arg0);
    hv_vcpu_set_reg(vcpu, HV_REG_X2, req->arg1);

    // INJECT DYNAMIC RAM SIZE INTO x3 FOR THE C KERNEL ALLOCATOR!
    hv_vcpu_set_reg(vcpu, HV_REG_X3, vm_mem_size_bytes);

    hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3c4);

    // Give each core its own 64KB stack descending from the top of dynamic memory!
    uint64_t stack_base = phys_base + vm_mem_size_bytes - (core_id * 65536);
    hv_return_t ret1 = hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, stack_base);
    hv_return_t ret2 = hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, stack_base);
    if (ret1 != HV_SUCCESS || ret2 != HV_SUCCESS) {
        dprintf(fd, "Failed to set SP! ret1=%x ret2=%x\n", ret1, ret2);
    }
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, phys_base);
#endif

    update_status(slot, "Running");
    if (core_id == 0) {
        dprintf(fd, "[VM-%d] Booting up with %d VCPUs and %llu MB of RAM!\n",
                client_id, req->num_cores, (unsigned long long)req->ram_mb);
    }

    struct timespec start_run, end_run, start_idle, end_idle;
    while (1) {
        if (varg->timer_pending) {
            hv_vcpu_set_pending_interrupt(vcpu, HV_INTERRUPT_TYPE_IRQ, true);
        }

        clock_gettime(CLOCK_MONOTONIC, &start_run);
        ret = hv_vcpu_run(vcpu);
        clock_gettime(CLOCK_MONOTONIC, &end_run);

        uint64_t run_ns = (end_run.tv_sec - start_run.tv_sec) * 1000000000ULL + (end_run.tv_nsec - start_run.tv_nsec);
        pthread_mutex_lock(&stats_mutex);
        active_clients[slot].busy_time_ns += run_ns;
        pthread_mutex_unlock(&stats_mutex);

        if (ret != HV_SUCCESS) break;
#if defined(__aarch64__)
        if (vcpu_exit->reason == HV_EXIT_REASON_CANCELED) {
            continue; // Handled before next run
        } else if (vcpu_exit->reason == HV_EXIT_REASON_EXCEPTION) {
            uint64_t syndrome = vcpu_exit->exception.syndrome;
            uint32_t ec = (syndrome >> 26) & 0x3f;

            if (ec == 0x16) { // HVC Trap
                // ESR ISS[15:0] carries the HVC imm16 (observed: syndrome
                // 0x5a000005 for hvc #5). On HVC exits PC already points at
                // the instruction AFTER the hvc (ELR_EL2 semantics), so
                // resuming must not advance PC or a guest instruction is
                // skipped.
                uint32_t imm = syndrome & 0xffff;
                if (imm == 1) {
                    dprintf(fd, "\n[VCPU-%d:%d] Core signaled graceful shutdown.\n", client_id, core_id);
                    break;
                } else if (imm == 2) {
                    dprintf(fd, "\n[VCPU-%d:%d] FATAL: Guest jumped to unhandled exception vector!\n", client_id, core_id);
                    break;
                } else if (imm == 3) {
                    varg->timer_pending = 0;
                    hv_vcpu_set_pending_interrupt(vcpu, HV_INTERRUPT_TYPE_IRQ, false);
                    continue;
                } else if (imm == 4) {
                    if (!varg->timer_active &&
                        pthread_create(&varg->timer_tid, NULL, timer_irq_thread, (void *)varg) == 0) {
                        varg->timer_active = 1;
                    }
                    continue;
                } else if (imm == 99) { // Idle Task trap
                    clock_gettime(CLOCK_MONOTONIC, &start_idle);
                    usleep(1000);
                    clock_gettime(CLOCK_MONOTONIC, &end_idle);

                    uint64_t idle_ns = (end_idle.tv_sec - start_idle.tv_sec) * 1000000000ULL + (end_idle.tv_nsec - start_idle.tv_nsec);
                    pthread_mutex_lock(&stats_mutex);
                    active_clients[slot].idle_time_ns += idle_ns;
                    pthread_mutex_unlock(&stats_mutex);

                    continue;
                } else if (imm == 5) { // RAM REPORTING
                    uint64_t x0_val = 0;
                    hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0_val);
                    pthread_mutex_lock(&stats_mutex);
                    active_clients[slot].used_mem_bytes = x0_val;
                    pthread_mutex_unlock(&stats_mutex);
                    continue;
                } else if (imm == 42) {
                    uint64_t x0_val = 0;
                    hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0_val);
                    dprintf(fd, "[GUEST DEBUG] ESR=0x%llx\n", (unsigned long long)x0_val);
                    continue;
                }

                uint64_t x0_val = 0;
                hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0_val);

                dprintf(fd, "[VCPU-%d:%d] HVC Trap: x0=%llu, syndrome=0x%llx, imm=0x%x\n", client_id, core_id, (unsigned long long)x0_val, (unsigned long long)syndrome, imm);

                pthread_mutex_lock(&stats_mutex);
                active_clients[slot].exits_handled++;
                snprintf(active_clients[slot].status, 63, "HVC Trap (x0: %llu)", (unsigned long long)x0_val);
                pthread_mutex_unlock(&stats_mutex);

                usleep(500000);
            } else if (ec == 0x01) { // WFI (Wait For Interrupt) Trap
                // Ignore, handled by HVC 99
            } else if (ec == 0x24) { // Data Abort (MMIO)
                uint64_t fault_addr = vcpu_exit->exception.physical_address;
                int is_write = (syndrome & (1 << 6));
                uint32_t srt = (syndrome >> 16) & 0x1f;

                if (fault_addr == 0x100000000ULL) { // UART Data Register
                    if (is_write) {
                        uint64_t val = 0;
                        hv_vcpu_get_reg(vcpu, HV_REG_X0 + srt, &val);
                        char c = (char)val;

                        dprintf(fd, "%c", c);

                        pthread_mutex_lock(&stats_mutex);
                        active_clients[slot].exits_handled++;
                        snprintf(active_clients[slot].status, 63, "UART TX: '%c'", c == '\n' ? ' ' : c);
                        int current_exits = active_clients[slot].exits_handled;
                        pthread_mutex_unlock(&stats_mutex);

                        if (c == '.' && current_exits % 30 == 0) {
                            dprintf(fd, "\r\n\r\n[Daemon] *** TIMER FIRED: ASSERTING HARDWARE IRQ PIN! ***\r\n");
                            hv_vcpu_set_pending_interrupt(vcpu, HV_INTERRUPT_TYPE_IRQ, true);
                        }
                    } else { // UART RX (Read)
                        pthread_mutex_lock(&stats_mutex);
                        active_clients[slot].exits_handled++;
                        pthread_mutex_unlock(&stats_mutex);
                        char c = 0;
                        recv(fd, &c, 1, MSG_DONTWAIT);
                        hv_vcpu_set_reg(vcpu, HV_REG_X0 + srt, c);
                    }
                    uint64_t pc = 0; hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
                    hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4);
                } else {
                    uint64_t pc = 0; hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
                    uint64_t v_fault_addr = vcpu_exit->exception.virtual_address;
                    dprintf(fd, "\r\n[VCPU-%d:%d] Unhandled Data Abort at PA: 0x%llx, VA: 0x%llx, PC: 0x%llx, Syndrome: 0x%llx\r\n",
                            client_id, core_id, (unsigned long long)fault_addr, (unsigned long long)v_fault_addr, (unsigned long long)pc, (unsigned long long)vcpu_exit->exception.syndrome);
                    printf("[DAEMON EXIT] Unhandled Data Abort at PA: %llx, PC: %llx\n", fault_addr, pc);

                    uint32_t instr1 = 0, instr2 = 0;
                    if (pc >= phys_base + 4 && pc < phys_base + vm_mem_size_bytes) {
                        instr1 = *(uint32_t*)((char*)varg->req->host_mem + (pc - 4 - phys_base));
                        instr2 = *(uint32_t*)((char*)varg->req->host_mem + (pc - phys_base));
                        dprintf(fd, "Instruction at PC-4: 0x%08x\r\n", instr1);
                        dprintf(fd, "Instruction at PC: 0x%08x\r\n", instr2);
                    }

                    uint64_t regs[10];
                    for(int i=0; i<10; i++) {
                        hv_vcpu_get_reg(vcpu, HV_REG_X0 + i, &regs[i]);
                    }
                    uint64_t elr_el1 = 0; hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &elr_el1);
                    uint64_t sp_el1 = 0; hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL1, &sp_el1);
                    uint64_t sp_el0 = 0; hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &sp_el0);
                    dprintf(fd, "Registers:\r\nX0=%llx X1=%llx X2=%llx X3=%llx X4=%llx X5=%llx X6=%llx X7=%llx X8=%llx X9=%llx\r\nSP_EL1=%llx SP_EL0=%llx\r\n",
                            regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7], regs[8], regs[9], sp_el1, sp_el0);

                    update_status(slot, "Data Abort");
                    break;
                }
            } else {
                printf("[DAEMON EXIT] Unhandled Exception EC=0x%x at PC=?\n", ec);
                update_status(slot, "Exception");
                break;
            }
        } else if (vcpu_exit->reason != HV_EXIT_REASON_CANCELED) {
            printf("[DAEMON EXIT] Unhandled Exit Reason=%x\n", vcpu_exit->reason);
            update_status(slot, "Error");
            break;
        }
#endif
    }

    update_status(slot, "Terminated");
    if (varg->timer_active) {
        varg->timer_stop = 1;
        pthread_join(varg->timer_tid, NULL);
    }
    hv_vcpu_destroy(vcpu);

cleanup:
    free(varg);
    int remaining = atomic_fetch_sub(&req->active_cores, 1) - 1;
    if (remaining == 0) {
        dprintf(fd, "\n[Daemon] All cores terminated. Tearing down VM and freeing %llu MB.\n", (unsigned long long)req->ram_mb);
        hv_vm_unmap(req->phys_base, req->vm_mem_size_bytes);
        free(req->host_mem);
        close(fd);
        pthread_mutex_destroy(&req->vm_mu);
        pthread_cond_destroy(&req->vm_cv);
        free(req);
    }
    return NULL;
}

static ssize_t read_exact(int fd, void *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, (char *)buf + got, len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

int main() {
    signal(SIGPIPE, SIG_IGN);   // dying clients must not kill the daemon

#if defined(__aarch64__)
    if (hv_vm_create(NULL) != HV_SUCCESS) {
#else
    if (hv_vm_create(HV_VM_DEFAULT) != HV_SUCCESS) {
#endif
        printf("Failed to provision system VM capability.\n");
        return 1;
    }

#if defined(__aarch64__)
    gic_init();
#endif

    memset(active_clients, 0, sizeof(active_clients));

    pthread_t mon_tid;
    pthread_create(&mon_tid, NULL, monitor_thread, NULL);

    int server_fd, client_fd;
    struct sockaddr_un addr;

    server_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(SOCKET_PATH);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path)-1);

    bind(server_fd, (struct sockaddr*)&addr, sizeof(addr));
    listen(server_fd, 5);

    int client_counter = 1;

    while (1) {
        client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0) continue;

        // Bounded handshake so a stale client can't wedge the accept loop.
        struct timeval tv;
        tv.tv_sec = 2;
        tv.tv_usec = 0;
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

        wire_req_t wire;
        memset(&wire, 0, sizeof(wire));
        if (read_exact(client_fd, &wire, sizeof(wire)) < 0) {
            dprintf(client_fd, "[Daemon] Bad request (client/daemon version mismatch? rebuild with make).\n");
            close(client_fd);
            continue;
        }
        wire.payload_path[255] = wire.initrd_path[255] = wire.cmdline[255] = '\0';

        // Legacy path expects non-blocking-ish reads for polled UART RX.
        tv.tv_sec = 0;
        tv.tv_usec = 1000; // 1ms timeout for reads
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

        client_req_t *req = calloc(1, sizeof(client_req_t));
        memcpy(req->payload_path, wire.payload_path, 256);
        memcpy(req->initrd_path, wire.initrd_path, 256);
        memcpy(req->cmdline, wire.cmdline, 256);
        req->arg0 = wire.arg0;
        req->arg1 = wire.arg1;
        req->ram_mb = wire.ram_mb;
        req->num_cores = (int)wire.num_cores;
        req->boot_mode = (int)wire.boot_mode;
        req->client_id = client_counter++;
        req->fd = client_fd;
        pthread_mutex_init(&req->vm_mu, NULL);
        pthread_cond_init(&req->vm_cv, NULL);

        if (req->num_cores <= 0 || req->num_cores > MAX_CORES) req->num_cores = 1;
        if (req->ram_mb <= 0) req->ram_mb = 1;

        if (req->boot_mode == BOOT_MODE_LINUX) {
            if (!gic_ok) {
                dprintf(client_fd, "[Daemon] Linux guests need the in-kernel GICv3 (macOS 15+); unavailable on this host.\n");
                goto reject;
            }
            if (req->ram_mb < 192) {
                dprintf(client_fd, "[Daemon] Linux guests need at least 192 MB of RAM (got %llu MB).\n",
                        (unsigned long long)req->ram_mb);
                goto reject;
            }
            if (access(req->payload_path, R_OK) != 0) {
                dprintf(client_fd, "[Daemon] Cannot read kernel image: %s\n", req->payload_path);
                goto reject;
            }
            if (req->initrd_path[0] && access(req->initrd_path, R_OK) != 0) {
                dprintf(client_fd, "[Daemon] Cannot read initrd: %s\n", req->initrd_path);
                goto reject;
            }
        }

        req->active_cores = req->num_cores + (req->boot_mode == BOOT_MODE_LINUX ? 1 : 0);
        req->vm_mem_size_bytes = req->ram_mb * 1024 * 1024;

        // Provision Custom Memory Size!
        size_t page_size = sysconf(_SC_PAGESIZE);
        posix_memalign(&req->host_mem, page_size, req->vm_mem_size_bytes);
        memset(req->host_mem, 0, req->vm_mem_size_bytes);

        pthread_mutex_lock(&mem_mutex);
        req->phys_base = next_phys_base;
        // Keep every VM base 2MB-aligned (arm64 Image placement rule).
        next_phys_base += (req->vm_mem_size_bytes + 0x1FFFFFULL) & ~0x1FFFFFULL;
        pthread_mutex_unlock(&mem_mutex);

        hv_vm_map(req->host_mem, req->phys_base, req->vm_mem_size_bytes, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);

        if (req->boot_mode == BOOT_MODE_LINUX) {
            pl011_init(&req->uart, client_fd);
            req->uart_intid = gic_spi_base + 1;
            req->vtimer_off = mach_absolute_time();

            pthread_t rx_tid;
            pthread_create(&rx_tid, NULL, linux_rx_thread, req);
            pthread_detach(rx_tid);

            for (int i = 0; i < req->num_cores; i++) {
                vcpu_thread_arg_t *varg = calloc(1, sizeof(vcpu_thread_arg_t));
                varg->req = req;
                varg->core_id = i;
                pthread_t tid;
                pthread_create(&tid, NULL, linux_vcpu_thread, varg);
                pthread_detach(tid);
            }
            continue;
        }

        FILE *f = fopen(req->payload_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END); long fsize = ftell(f); fseek(f, 0, SEEK_SET);
            fread(req->host_mem, 1, fsize, f);
            fclose(f);
        } else {
            dprintf(client_fd, "Failed to open payload.\n");
            hv_vm_unmap(req->phys_base, req->vm_mem_size_bytes);
            free(req->host_mem);
            close(client_fd);
            free(req);
            continue;
        }

        // Spin up VCPUs
        for (int i = 0; i < req->num_cores; i++) {
            vcpu_thread_arg_t *varg = calloc(1, sizeof(vcpu_thread_arg_t));
            varg->req = req;
            varg->core_id = i;
            pthread_t tid;
            pthread_create(&tid, NULL, vcpu_thread, varg);
            pthread_detach(tid);
        }
        continue;

    reject:
        close(client_fd);
        pthread_mutex_destroy(&req->vm_mu);
        pthread_cond_destroy(&req->vm_cv);
        free(req);
    }

    return 0;
}
