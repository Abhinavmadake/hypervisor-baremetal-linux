# Bare-Metal macOS Hypervisor (Apple Silicon)

A hardware-accelerated Type-2 hypervisor built from scratch on macOS using the
native `Hypervisor.framework`. It boots **real, unmodified Linux** (SMP, up to
8 vCPUs): the daemon implements a GICv3 interrupt controller (via the macOS 15+
in-kernel `hv_gic` API), an emulated ARM PL011 UART, PSCI 1.1 firmware calls
over HVC, and generates a device tree on the fly — everything a stock arm64
kernel expects from firmware. No QEMU, no emulation: guest code runs natively
on the Apple Silicon CPU.

---

## 🚀 Features

- **True Bare-Metal Execution**: ARM64 guest code runs natively on the Apple Silicon CPU via `Hypervisor.framework`.
- **Boots Real Linux**: Loads a stock arm64 Linux `Image` + initramfs, builds a DTB in memory, and boots to an interactive BusyBox shell in seconds.
- **Symmetric Multiprocessing (SMP)**: Up to 8 vCPUs, with secondaries brought online through PSCI `CPU_ON` — one host thread per vCPU.
- **GICv3 Interrupt Controller**: Distributor + per-vCPU redistributors via the macOS 15+ in-kernel `hv_gic` API, driving the UART SPI and the virtual-timer PPI.
- **Interrupt-Driven Console**: Emulated ARM PL011 UART with an RX FIFO; Ctrl-C and friends go to the guest, Ctrl-] detaches.
- **Virtual Memory Provisioning**: Dynamically maps an isolated, configurable-size physical memory window per VM.
- **Efficient Idle**: WFI traps sleep the host thread until the guest's next timer deadline, so an idle VM doesn't burn a host core.
- **Live Dashboard**: ANSI-based terminal dashboard showing active VCPUs, CPU usage, RAM consumption, and trap counts in real time.

---

## 🗂️ Project Structure

| File | Description |
|------|-------------|
| `hv_daemon.c` | Hypervisor host — provisions VMs, handles traps (HVC, MMIO, IRQ), GICv3 + PSCI + vtimer plumbing, runs the live dashboard |
| `hv_client.c` | CLI client — sends boot requests to the daemon and streams console I/O to/from the terminal |
| `linux_guest.c` | Linux guest support — arm64 `Image` loader, guest memory layout, DTB generation, PL011 UART device model |
| `fdt.c` | Minimal flattened-device-tree (DTB) writer — no external `dtc` dependency |
| `get_linux.sh` | Downloads a tiny Linux (Alpine aarch64 `virt` kernel + BusyBox initramfs) and unwraps the EFI-zboot/gzip wrapper into a raw `Image` |
| `entitlements.plist` | macOS entitlements required for `Hypervisor.framework` access |
| `Makefile` | Builds daemon and client |
| `run.sh` | One-command build & launch script |
| `tests/` | Test harness — unit tests, wire-protocol fuzzing, boot tests, crash probes (`tests/run_tests.sh`) |
| `CHANGELOG.md` | Notable changes, features, and bug fixes over time |
| `KNOWN_BUGS.md` | Open bugs, by-design limitations, and disproven claims |

---

## ▶️ Quick Start

```bash
cd hv_project
./run.sh
```

This builds the project, launches the hypervisor daemon in a new terminal
window, downloads a tiny Linux on first run, and boots it with the RAM size
and CPU count you choose.

---

## 💻 Manual Usage

**1. Start the Hypervisor Daemon** (in a dedicated terminal):
```bash
./hv_daemon
```

**2. Boot Linux** (in another terminal):
```bash
./get_linux.sh                                # one-time download (~45 MB)
./hv_client linux/Image linux/initramfs       # 1 CPU, 512 MB
./hv_client linux/Image linux/initramfs 4 1024   # 4 CPUs, 1 GB
```

| Argument | Default | Description |
|----------|---------|-------------|
| `Image` | — | arm64 Linux kernel `Image` (any stock build works, not just Alpine's) |
| `initrd` | none | initramfs path, or `-` for none |
| `num_cores` | 1 | Number of VCPUs (max 8) |
| `ram_mb` | 512 | RAM allocated to the VM in MB (min 192) |
| `cmdline...` | `console=ttyAMA0 earlycon` | Extra args replace the kernel command line |

Linux boots to an interactive BusyBox shell in a few seconds:

```
[    0.000000] Booting Linux on physical CPU 0x0000000000 [0x610f0000]
[    0.000000] Machine model: macos-hv-virt
[    0.000000] psci: PSCIv1.1 detected in firmware.
[    0.022736] smp: Bringing up secondary CPUs ...
[    0.023241] CPU1: Booted secondary processor 0x0000000001 [0x610f0000]
...
~ # uname -a
Linux (none) 6.18.35-0-virt #1-Alpine SMP PREEMPT_DYNAMIC aarch64 Linux
```

Inside the console **Ctrl-C, Ctrl-Z, etc. go to the guest**; press **Ctrl-]**
to detach (which shuts the VM down). `poweroff -f` inside the guest powers it
off via PSCI.

Notes:
- Requires macOS 15+ (in-kernel GICv3 API). The GIC is created at daemon
  startup; redistributor frames are handed out in vCPU creation order, so
  boot each Linux VM on a freshly started daemon for a contiguous layout.
- One Linux VM at a time (it owns the GIC distributor).

---

## 🔧 How It Works

### What the daemon provides to Linux

| Component | Implementation |
|-----------|----------------|
| Interrupt controller | GICv3 via macOS's in-kernel `hv_gic_*` API (distributor `0x08000000`, redistributors `0x080A0000`) |
| Console | Emulated ARM PL011 UART at `0x09000000`, RX interrupt via GIC SPI |
| Timer | ARM generic virtual timer: `HV_EXIT_REASON_VTIMER_ACTIVATED` → PPI 27 injected through `GICR_ISPENDR0` |
| Firmware calls | PSCI 1.1 over HVC (SMCCC): `CPU_ON` (SMP bring-up), `SYSTEM_OFF`, `SYSTEM_RESET`, feature probing |
| Hardware description | Device tree built in memory by `fdt.c` (RAM, CPUs, GIC, UART, timer, PSCI, clocks) |
| Boot protocol | arm64 `Image` header parsing, 2 MB-aligned load, `x0` = DTB, EL1h entry, initramfs via `chosen` node |
| Idle | WFI traps sleep the host thread until the guest's next timer deadline |

### The exit loop

Each vCPU runs on its own host thread inside `hv_vcpu_run()`. VM exits are
dispatched on the ESR exception class: `HVC` (EC 0x16) handles PSCI/SMCCC
firmware calls, `WFI` (EC 0x01) sleeps the host thread until the guest's next
timer deadline, data aborts (EC 0x24) implement PL011 MMIO, and trapped
system-register accesses (EC 0x18) are RAZ/WI. Timer expiry arrives as a
dedicated `VTIMER_ACTIVATED` exit and is injected as PPI 27 through the GIC
redistributor.

---

## 📋 Build Requirements

- macOS 15+ on Apple Silicon (M1/M2/M3/M4) — the in-kernel GICv3 API is required
- Xcode Command Line Tools (`clang`)
- Python 3 (used by `get_linux.sh` and the test harness)
