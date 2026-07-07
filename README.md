# Bare-Metal macOS Hypervisor (Apple Silicon)

A fully functional, hardware-accelerated Type-2 Hypervisor built from scratch on macOS using the native `Hypervisor.framework`. It boots a bare-metal ARM64 OS kernel with an interactive shell, preemptive multitasking, and dynamic memory allocation — all running directly on Apple Silicon hardware without emulation.

It also boots **real, unmodified Linux** (SMP, up to 8 vCPUs): the daemon implements a GICv3 interrupt controller (via the macOS 15+ in-kernel `hv_gic` API), an emulated ARM PL011 UART, PSCI 1.1 firmware calls over HVC, and generates a device tree on the fly — everything a stock arm64 kernel expects from firmware.

---

## 🚀 Features

- **True Bare-Metal Execution**: ARM64 guest code runs natively on the Apple Silicon CPU via `Hypervisor.framework`.
- **Virtual Memory Provisioning**: Dynamically maps isolated physical memory blocks (configurable size) for guest VMs.
- **Memory-Mapped I/O (MMIO)**: Intercepts Data Aborts to simulate a Virtual UART Serial Port for bidirectional console I/O.
- **Symmetric Multiprocessing (SMP)**: Spawns multi-core VMs sharing the same physical memory on separate host threads with dynamically offset stack pointers.
- **Hardware Interrupt Injection**: Implements an ARM64 Exception Vector Table with OS-level hardware timer ticks via virtual IRQ injection for preemptive scheduling.
- **Preemptive Multitasking**: Round-robin scheduler with sleep/wake support, background tasks, and cooperative + preemptive context switching.
- **Dynamic Memory Allocator**: Simple bump allocator with heap tracking and `malloc` support inside the guest OS.
- **Live Dashboard**: ANSI-based terminal dashboard showing active VCPUs, CPU usage, RAM consumption, and trap counts in real time.
- **Boots Real Linux**: Loads a stock arm64 Linux `Image` + initramfs, builds a DTB in memory, and boots to an interactive BusyBox shell — with SMP secondaries brought online through PSCI `CPU_ON` and an interrupt-driven virtual PL011 console.

---

## 🗂️ Project Structure

| File | Description |
|------|-------------|
| `hv_daemon.c` | Hypervisor host — provisions VMs, handles traps (HVC, MMIO, IRQ), GICv3 + PSCI + vtimer plumbing for Linux guests, runs the live dashboard |
| `hv_client.c` | CLI client — sends boot requests to the daemon and streams console I/O to/from the terminal |
| `linux_guest.c` | Linux guest support — arm64 `Image` loader, guest memory layout, DTB generation, PL011 UART device model |
| `fdt.c` | Minimal flattened-device-tree (DTB) writer — no external `dtc` dependency |
| `boot.s` | ARM64 bootstrap assembly — sets up stack, exception vectors, context switch routines |
| `kernel.c` | Bare-metal C kernel — interactive shell, task scheduler, memory allocator, MMU setup |
| `extract_bin.py` | Strips Mach-O headers to produce a flat binary blob for guest execution |
| `get_linux.sh` | Downloads a tiny Linux (Alpine aarch64 `virt` kernel + BusyBox initramfs) and unwraps the EFI-zboot/gzip wrapper into a raw `Image` |
| `linker.ld` | Linker script targeting the guest physical address space (`0x80000000`) |
| `entitlements.plist` | macOS entitlements required for `Hypervisor.framework` access |
| `Makefile` | Builds everything: daemon, client, and the guest kernel binary |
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

This will build the project, launch the hypervisor daemon in a new terminal window, and prompt you for a RAM size to boot the guest OS.

---

## 💻 Manual Usage

**1. Start the Hypervisor Daemon** (in a dedicated terminal):
```bash
./hv_daemon
```

**2. Launch a VM** (in another terminal):
```bash
./hv_client client_ckernel.bin [arg1] [arg2] [num_cores] [ram_mb]
```

| Argument | Default | Description |
|----------|---------|-------------|
| `arg1` | 0 | Value injected into guest register `x0` |
| `arg2` | 0 | Value injected into guest register `x1` |
| `num_cores` | 1 | Number of VCPUs (max 8) |
| `ram_mb` | 1 | RAM allocated to the VM in MB |

**Example:**
```bash
./hv_client client_ckernel.bin 0 0 1 128
```
Boots the bare-metal OS with 1 core and 128 MB of RAM.

---

## 🐧 Booting Tiny Linux

The daemon can boot a stock (unmodified) arm64 Linux kernel. Fetch a tiny one
(Alpine's `virt` kernel + BusyBox initramfs, ~45 MB total) and boot it:

```bash
./get_linux.sh                                      # one-time download
./hv_client --linux linux/Image linux/initramfs     # 1 CPU, 512 MB
./hv_client --linux linux/Image linux/initramfs 4 1024   # 4 CPUs, 1 GB
```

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
off via PSCI. Any generic arm64 kernel `Image` works, not just Alpine's —
point `--linux` at your own build. Extra arguments after `ram_mb` replace the
kernel command line (default: `console=ttyAMA0 earlycon`).

Notes:
- Requires macOS 15+ (in-kernel GICv3 API). The GIC is created at daemon
  startup; redistributor frames are handed out in vCPU creation order, so
  boot Linux VMs on a freshly started daemon for a contiguous layout.
- One Linux VM at a time (it owns the GIC distributor); flat-binary VMs can
  run alongside it.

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

---

## 🖥️ Guest OS Shell Commands

Once the VM boots, you get an interactive shell (`root@hv-guest:~#`):

| Command | Description |
|---------|-------------|
| `help` | Show available commands |
| `meminfo` | Display physical memory layout (base, heap, limit) |
| `echo <text>` | Print text to the console |
| `malloc` | Allocate 1024 bytes from the heap |
| `run A` | Start background Task A (prints periodically) |
| `run B` | Start background Task B (prints periodically) |
| `load <cpu%> [mem_mb]` | Start a load task consuming CPU% and optionally allocating memory |
| `tasks` | List all running background tasks |
| `kill <id>` | Terminate a background task by ID |
| `clear` | Clear the screen |
| `halt` | Gracefully shut down the VM |

---

## 🔧 How It Works

### Hypervisor ↔ Guest Communication

The guest communicates with the hypervisor via `HVC` (Hypervisor Call) traps:

| HVC # | Purpose |
|-------|---------|
| `hvc #0` | SMCCC/PSCI firmware call (Linux guests: function ID in `x0`) |
| `hvc #1` | Graceful shutdown |
| `hvc #2` | Fatal exception report |
| `hvc #3` | Acknowledge timer IRQ |
| `hvc #4` | Start hardware timer thread |
| `hvc #5` | Report RAM usage (x0 = bytes used) |
| `hvc #42` | Debug: print ESR value |
| `hvc #99` | Idle task yield (sleep host-side) |

### UART (Virtual Serial Port)

Guest reads/writes to physical address `0x100000000` are intercepted as Data Aborts and routed through the daemon as a virtual UART — providing bidirectional console I/O between the guest shell and the host terminal.

### Preemptive Scheduling

The daemon spawns a `timer_irq_thread` that injects hardware IRQs into the guest at regular intervals. The guest's exception vector table handles these IRQs by saving/restoring full register context and calling the round-robin `schedule()` function to switch between tasks.

---

## 📋 Build Requirements

- macOS on Apple Silicon (M1/M2/M3/M4)
- Xcode Command Line Tools (`clang`, `ld`)
- Python 3 (for `extract_bin.py` / `get_linux.sh`)
- macOS 15+ for Linux guests (in-kernel GICv3); the bare-metal kernel works on older versions
