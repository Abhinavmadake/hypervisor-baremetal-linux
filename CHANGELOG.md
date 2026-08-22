# Changelog

All notable changes to this project are recorded here. Format follows
[Keep a Changelog](https://keepachangelog.com/); this project has no version
tags yet, so everything since the `fix-payload-extraction` branch is grouped as
**Unreleased** — committed, but not cut as a release — followed by dated
history. Entries are newest-first within that group.

Known unfixed bugs and design limitations live in [KNOWN_BUGS.md](KNOWN_BUGS.md).

## [Unreleased]

### Removed — custom bare-metal guest OS (2026-07-15)
- The hand-written guest OS and its flat-binary boot mode are gone; the
  hypervisor now boots Linux only. Deleted: `kernel.c`, `boot.s`, `linker.ld`,
  `extract_bin.py`, and the `client_ckernel.bin` build product.
- `hv_daemon.c` lost the flat-mode exit loop (`vcpu_thread`, the `hvc #1..#99`
  scheme, the polled `0x100000000` UART) and `timer_irq_thread`; the Linux
  path (`linux_vcpu_thread`, GICv3/PSCI/PL011/vtimer) is unchanged.
- **Wire protocol shrank from 800 to 784 bytes** (dropped `arg0`/`arg1`/
  `boot_mode`; `payload_path` renamed `kernel_path`). As before, rebuild
  client and daemon together.
- `hv_client` usage is now `hv_client <Image> [initrd|-] [cores] [ram_mb]
  [cmdline...]` — the `--linux` flag and the flat-payload form are gone.
- `run.sh` boots Linux directly (the interactive/multi-VM menu modes were
  flat-mode only).
- Tests: the legacy-kernel and flat-concurrency phases were removed and the
  remaining phases renumbered; the oversized-payload crash probe (BUG-001)
  went with the flat loader, while the giant-RAM probe (BUG-002) now drives
  the Linux path.
- Suite after the removal: **22 integration checks passed, 0 failed, 1 crash**
  — the BUG-002 probe (`EXC_BAD_ACCESS` at `0x0`, `__bzero` ← `main`), which
  the harness reports and does not fix. Plus 79 unit checks, 0 failed.
  Re-run 2026-08-10 on the same tree: unchanged, both real Linux boots
  (1-core poweroff, 2-core PSCI `CPU_ON`) still pass.
- KNOWN_BUGS: BUG-001 and BUG-005…BUG-008 plus the flat-mode notes are marked
  **Retired** — recorded history, removed rather than fixed. BUG-002 (NULL
  `memset` on failed `posix_memalign`) and BUG-004 (dashboard slot leak)
  remain reachable and remain open.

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
  malformed wire requests the real client can't express — 800 bytes then,
  784 now).
- Run at the time: 34 integration checks passed, 0 failed, 2 daemon crashes
  found (see KNOWN_BUGS.md). For the current figures see *Removed* above.
- Note: bringing the harness up surfaced three bugs in the *test code itself*
  (a shared static path buffer, a partial-request socket that never read the
  reply, and a too-short bad-magic fixture); all fixed in `tests/`. No project
  source was changed to accommodate the tests.

### Changed
- **Wire protocol grew to a fixed 800 bytes** (paths + cmdline + args +
  cores/mode), guarded by `_Static_assert`. `hv_client` and `hv_daemon` must be
  rebuilt together — a mismatched pair cannot communicate. (Superseded by the
  784-byte layout when the flat boot mode was removed — see *Removed* above.)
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
