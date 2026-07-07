# Known bugs & limitations

Registry of open bugs, by-design limitations, and previously-suspected issues
that were investigated and disproven. Fixes land in
[CHANGELOG.md](CHANGELOG.md).

- **Severity**: High (memory-safety / crash reachable normally) · Medium
  (crash needs unusual input) · Low (cosmetic / by-design).
- **Status**: Open (unfixed) · By-design · Not-a-bug.

Each entry: where it lives, how to reproduce, what actually happens, and — for
open bugs — a fix direction. The two open bugs below were found by the test
harness and are **deliberately left unfixed** (reported, not patched).

---

## Open bugs

### BUG-001 — Oversized flat payload overflows guest RAM buffer
- **Severity:** High · **Status:** Open
- **Where:** `hv_daemon.c`, `main()`, legacy loader
  `fread(req->host_mem, 1, fsize, f)` (~line 1157). `host_mem` is allocated to
  `ram_mb` megabytes, but the whole file (`fsize`) is read in with no bound.
- **Repro:** `./hv_client <flat-binary larger than ram_mb MB> 0 0 1 1`
  (any payload ≥ ~2 MB with `ram_mb = 1`). Reachable through the normal client.
- **What happens:** heap overflow. The corruption does not fault at the
  `fread` — it surfaces later as `SIGSEGV` inside `hv_vcpu_run`
  (`Hypervisor` `Gic::set_ppi`, `KERN_INVALID_ADDRESS at 0xfffffffffffffff8`).
- **Fix direction:** reject files larger than the RAM window, or cap the read
  to `vm_mem_size_bytes`. The Linux loader (`linux_load_guest`) already does
  this check. (clang also flags the unchecked `fread` return here.)

### BUG-002 — Giant RAM request dereferences NULL
- **Severity:** Medium · **Status:** Open
- **Where:** `hv_daemon.c`, `main()`: `posix_memalign(&req->host_mem, …)`
  return value is ignored (~line 1123), then `memset(req->host_mem, 0, …)`
  (~line 1124).
- **Repro:** `./hv_client client_ckernel.bin 0 0 1 200000000` (~190 TB).
- **What happens:** the allocation fails, `host_mem` stays NULL, and the
  `memset` dereferences it → `SIGSEGV` in `__bzero ← main`,
  `KERN_INVALID_ADDRESS at 0x0`.
- **Fix direction:** check the `posix_memalign` return and reject with a
  message; optionally clamp `ram_mb` to a sane maximum.

---

## Limitations (by design, not crashes)

### LIM-001 — One Linux VM per daemon; boot on a fresh daemon
- **Severity:** Low · **Status:** By-design
- The in-kernel GIC hands out redistributor frames in vCPU **creation order**
  and never reclaims them. A Linux VM needs its frames contiguous; the daemon
  verifies this and, if they aren't, refuses to boot with "Non-contiguous GIC
  redistributors" (a graceful rejection, not a crash). Practically: boot each
  Linux VM on a freshly started daemon, and run only one Linux VM at a time (it
  owns the GIC distributor). Flat-binary VMs can run alongside it.

### LIM-002 — Client/daemon wire protocol is lockstep
- **Severity:** Low · **Status:** By-design
- The 800-byte wire protocol has no version field. A mismatched `hv_client` /
  `hv_daemon` pair cannot communicate; the daemon replies with a hint and
  closes the connection. Rebuild both with `make`.

---

## Investigated — not a bug

### NR-001 — "Second sequential flat VM corrupts the first"
- **Status:** Not-a-bug (verified 2026-07-07)
- Earlier notes claimed a second flat VM loaded at a higher physical base would
  write its heap into the first VM's region because the guest hardcodes base
  `0x80000000`. **This is false in the current code.** `boot.s` computes the
  base PC-relatively (`adr x2, _start`) and passes it to
  `kmain(core_id, ram_size, phys_base)`.
- **Evidence:** with VM1 at `0x80000000`, a second VM correctly reported
  `Base Address : 0x84001000`, heap entirely in `0x84xxxxxx`, and zero data
  aborts. Do not re-open without a fresh reproduction.

---

## Maintaining this file
- Add open bugs as `BUG-00N` with repro + where + what-happens; move them to the
  CHANGELOG `Fixed` section (and delete or mark them here) once resolved.
- Record disproven claims under "Investigated — not a bug" so they aren't
  re-litigated — several past "confirmed" diagnoses in this project turned out
  to be wrong when checked against the source.
