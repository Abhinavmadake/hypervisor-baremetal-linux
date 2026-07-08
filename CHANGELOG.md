# Changelog

All notable changes to this project are recorded here. Format follows
[Keep a Changelog](https://keepachangelog.com/); this project has no version
tags yet, so work is grouped as **Unreleased** (in the working tree, not yet
committed) followed by dated committed history.

Known unfixed bugs and design limitations live in [KNOWN_BUGS.md](KNOWN_BUGS.md).

## [Unreleased]

### Added — real Linux guest support (2026-07-07)
- Boot a stock, unmodified arm64 Linux `Image` + initramfs to an interactive
  shell, with SMP up to 8 vCPUs.
- **GICv3 interrupt controller** via the macOS 15+ in-kernel `hv_gic_*` API
  (`gic_init()` in `hv_daemon.c`), created once at daemon startup before any
  vCPU exists.
- **PSCI 1.1 over HVC/SMCCC** (`handle_smccc`, `psci_cpu_on`): `VERSION`,
  `CPU_ON` (SMP bring-up), `SYSTEM_OFF`, `SYSTEM_RESET`, `FEATURES`,
  `MIGRATE_INFO_TYPE`. Coexists with the legacy `hvc #1..#99` scheme.
- **PL011 UART model** (`linux_guest.c`): RX FIFO, interrupt line via GIC SPI,
  PrimeCell identification registers.
- **Virtual timer**: `HV_EXIT_REASON_VTIMER_ACTIVATED` injects PPI 27 through
  `GICR_ISPENDR0`, with a watchdog in the console-reader thread.
- **Device tree** generated in memory by a new minimal FDT writer (`fdt.c`),
  no external `dtc` dependency.
- **arm64 Image loader** (`linux_load_guest`): header parse, 2 MB-aligned load,
  initramfs + DTB placement, EFI-zboot/gzip detection.
- New client mode `hv_client --linux <Image> [initrd|-] [cores] [ram_mb] [cmdline...]`.
- `get_linux.sh` downloads Alpine's `virt` kernel + initramfs and unwraps the
  EFI-zboot wrapper into a raw `Image`.
- `run.sh` mode 3 ("Tiny Linux").
- New files: `fdt.c`, `fdt.h`, `linux_guest.c`, `linux_guest.h`, `get_linux.sh`.

### Added — test harness (2026-07-07)
- `tests/` suite: `run_tests.sh` (build + daemon lifecycle + crash detection),
  `unit_tests.c` (79 pure-logic checks for the FDT writer, Image loader, and
  PL011 model — no Hypervisor.framework needed), `raw_proto.py` (sends
  malformed 800-byte wire requests the real client can't express).
- Latest run: 34 integration checks passed, 0 failed, 2 daemon crashes found
  (see KNOWN_BUGS.md).
- Note: bringing the harness up surfaced three bugs in the *test code itself*
  (a shared static path buffer, a partial-request socket that never read the
  reply, and a too-short bad-magic fixture); all fixed in `tests/`. No project
  source was changed to accommodate the tests.

### Changed
- **Wire protocol grew to a fixed 800 bytes** (paths + cmdline + args +
  cores/mode), guarded by `_Static_assert`. `hv_client` and `hv_daemon` must be
  rebuilt together — a mismatched pair cannot communicate.
- Every vCPU (including legacy flat-binary guests) is now assigned a unique
  MPIDR affinity, required by the shared GIC.
- `Makefile` builds `linux_guest.c` + `fdt.c` into the daemon.
- `README.md` documents Linux boot, the virtual platform, and requirements.

### Fixed
- **Use-after-free of `req->cores[]` (BUG-003, 2026-07-08).** A Linux vCPU thread
  freed its `vcpu_thread_arg_t` without clearing `req->cores[core_id]`, while
  `stop_vm()`, the RX-arrival kick, the vtimer watchdog and `psci_cpu_on()` all
  walk that array. A vCPU now unpublishes itself under `vm_mu` *before*
  `hv_vcpu_destroy()`, which closes a second window where a reader could pass a
  destroyed `hv_vcpu_t` to `hv_vcpus_exit()`.
  Core 0's redistributor-contiguity loop was the site that actually crashed: it
  walked `req->cores[i]` **unlocked and unguarded** while a secondary could tear
  itself down. It now snapshots each vCPU handle and MPIDR affinity under
  `vm_mu`, and refuses the boot ("Core lost") if a core vanished mid-load.
  Trigger: hang up the client (Ctrl-]) while core 0 is inside `linux_load_guest`
  — `linux_rx_thread` calls `stop_vm()`, a parked secondary wakes, exits, frees.
  Verified with AddressSanitizer, using a 400 ms probe inserted into a scratch
  copy to widen the window: `heap-use-after-free` 5/5 runs before, 0/5 after.
- `get_linux.sh` produced a non-bootable kernel: Alpine's `vmlinuz-virt` is an
  EFI-zboot PE wrapper, not a raw `Image`. Now unwrapped (zboot/gzip/raw).
- 4-core Linux SMP failed with "Non-contiguous GIC redistributors": vCPU
  threads created their vCPUs in a racy order while HVF assigns redistributor
  frames in creation order. vCPU creation is now serialized by `core_id`.
- A stale or old-protocol client could wedge the daemon's accept loop. The
  handshake now uses a bounded (2 s) `read_exact` and replies with a
  version-mismatch hint instead of blocking.
- `SIGPIPE` is ignored so a client dying mid-session cannot kill the daemon.

## 2026-07-06 (committed, branch `fix-payload-extraction`)

### Fixed
- Infinite loop on HVC trap; the trap result is now printed to the client
  (`e68c63e`). On HVC exits the PC already points past the `hvc`, so resuming
  must not advance it again.
- Mach-O payload extraction for object files (`7345f66`).

### Added
- `AGENT_SYNC.md` to coordinate work (`013fe43`; later removed in the working
  tree).
- `0ee3399` — baseline before crash fixes and cleanup.
