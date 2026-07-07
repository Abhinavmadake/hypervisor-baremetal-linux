# Test harness

A self-contained test suite for the hypervisor. It **reports** failures and
crashes; it never edits project source. Run from anywhere:

```bash
tests/run_tests.sh
```

Environment toggles: `SKIP_LINUX=1` (skip the real-Linux boots),
`SKIP_ROBUSTNESS=1` (skip the crash probes).

## What it checks

| Phase | Coverage |
|-------|----------|
| 0 build | `make` succeeds; daemon/client/guest-kernel artifacts exist |
| 1 unit | `unit_tests.c` — fdt writer, arm64 Image loader, PL011 model (79 checks, no Hypervisor.framework needed) |
| 2 client args | usage, `realpath` rejection, "daemon not running" |
| 3 wire protocol | truncated / empty / oversized requests; Linux RAM floor, missing kernel/initrd, bad-magic and gzip kernels — daemon must survive each |
| 4 legacy kernel | boot banner, `help`/`meminfo`/`malloc`/`halt`, `run A` preemption, core-count clamp (99→1, and 4) |
| 5 real Linux | 1-core boot to userspace + PSCI poweroff; 2-core SMP via PSCI `CPU_ON` (fresh daemon per boot) |
| 6 concurrency | two flat VMs on one daemon |
| 7 robustness probes | hostile input that may expose latent daemon bugs (see below) |

## Files

- `unit_tests.c` — pure-logic unit tests. Build:
  `clang -Wall -I.. -o unit_tests unit_tests.c ../linux_guest.c ../fdt.c`
- `raw_proto.py` — speaks the 800-byte wire protocol directly, so it can send
  malformed / hostile requests the real `hv_client` would never emit.
- `run_tests.sh` — orchestrator. Manages the daemon lifecycle (one at a time —
  they share `/tmp/hv_daemon.sock`), detects crashes via liveness + exit
  signal, and pulls the faulting frames from the matching macOS `.ips` report.

## Crash policy

Phase 7 deliberately feeds hostile input. When the daemon dies the harness
records it as a **CRASH** (exit signal + real faulting frames from the crash
report) and continues on a fresh daemon. It does **not** patch the source —
fixes are left to the maintainer. The harness's own exit status is non-zero if
anything failed or crashed.

Two crashes are currently expected findings (both reachable through the normal
`hv_client`, not just the raw tool):

1. **Oversized flat payload** — a flat binary larger than `ram_mb` overflows the
   RAM-sized `host_mem` buffer (`main()` freads the whole file with no size
   cap). The heap corruption surfaces as a SIGSEGV, typically inside
   `hv_vcpu_run`. Repro: `./hv_client <file-bigger-than-RAM> 0 0 1 1`.
2. **Absurd RAM request** — `posix_memalign` fails, `host_mem` stays NULL, and
   `main()` `memset`s it before checking. SIGSEGV in `__bzero`. Repro:
   `./hv_client client_ckernel.bin 0 0 1 200000000`.
