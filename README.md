# Bare-Metal macOS Hypervisor (Apple Silicon)

A fully functional, hardware-accelerated Type-2 Hypervisor built from scratch on macOS using the native `Hypervisor.framework`.

## 🚀 Features
- **True Bare-Metal Execution**: ARM64 guest assembly runs natively on the Apple Silicon CPU without emulation.
- **Virtual Memory Provisioning**: Dynamically maps isolated physical memory blocks for guest VMs.
- **Memory-Mapped I/O (MMIO)**: Intercepts Data Aborts to simulate a Virtual UART Serial Port for string output.
- **Symmetric Multiprocessing (SMP)**: Spawns multi-core VMs sharing the same physical memory but executing on separate parallel host threads. Stack pointers are dynamically offset to prevent corruption.
- **Hardware Interrupt Injection**: Implements an Exception Vector Table and OS-level hardware timer ticks via virtual IRQ injection.

---

## 🗂️ Project Architecture

1. **`hv_daemon.c`**
   The persistent background hypervisor host. It provisions virtualization, opens a UNIX socket (`/tmp/hv_daemon.sock`), and waits for payloads. It features a live ANSI dashboard that tracks all active VCPUs, their memory, and trap intercepts.
   
2. **`hv_client.c`**
   A lightweight CLI utility that connects to the daemon, dispatches the compiled `.bin` payload (and optional register arguments), and streams the execution logs back to your terminal in real-time.

3. **`client_*.s` (Guest Payloads)**
   Raw ARM64 bare-metal payloads that explore different CPU features. They are stripped of Mach-O headers into pure instruction blobs using `extract_bin.py`.

4. **`run.sh`**
   An interactive bash script to effortlessly build the project and run the various feature demonstrations.

---

## 🧪 Demonstration Payloads

- **`client_mmio.s`**: Loops over a string and writes it character-by-character to an unmapped physical address (`0x90000000`). This violently traps the hardware so the hypervisor can parse the CPU register and print the character to the terminal.
- **`client_smp.s`**: Bootstraps 4 distinct CPU cores sharing memory. Core 0 initializes as the Boot Processor, while Cores 1, 2, and 3 report as secondary cores using interleaved MMIO.
- **`client_irq.s`**: Programs an ARM64 Exception Vector Table (`VBAR_EL1`). The hypervisor aggressively injects hardware interrupts (IRQs) into the guest mid-execution, forcing an OS-level context switch.
- **`client_add.s` / `client_mul.s`**: Takes two arguments injected directly into registers `x0` and `x1` by the hypervisor, computes math, and traps back to the host via `HVC`.

---

## ▶️ Quick Start

Simply run the interactive launch script. It will automatically build the daemon, clients, and payloads, launch the daemon in a new window, and give you an interactive menu to spawn VMs!

```bash
cd /Users/abhinavmadake/hv_project
./run.sh
```

---

## 💻 Manual CLI Usage

If you prefer to bypass the interactive menu, you can dispatch payloads manually. 

1. **Start the Hypervisor Monitor** (Run this once in a dedicated terminal window):
   ```bash
   ./hv_daemon
   ```

2. **Dispatch a Payload** (Run this in any other terminal):
   ```bash
   ./hv_client <payload.bin> [arg1] [arg2] [num_cores]
   ```
   
   **Arguments:**
   - `<payload.bin>`: Path to the compiled assembly payload (e.g., `client_add.bin`).
   - `[arg1]`: (Optional) Integer injected directly into the guest CPU's `x0` or `x1` register. Defaults to 0.
   - `[arg2]`: (Optional) Integer injected directly into the guest CPU's `x1` or `x2` register. Defaults to 0.
   - `[num_cores]`: (Optional) Number of parallel SMP VCPUs to spin up. Defaults to 1. Max is 8.

**Examples:**
- `./hv_client client_add.bin 50 100 1` *(Single core math: 50 + 100)*
- `./hv_client client_smp.bin 0 0 4` *(Spawns a 4-Core VM)*
- `./hv_client client_irq.bin` *(Spawns the Hardware Interrupt OS scheduler)*
