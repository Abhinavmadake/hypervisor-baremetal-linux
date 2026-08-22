# Known bugs & limitations

Registry of open bugs, by-design limitations, and previously-suspected issues
that were investigated and disproven. Fixes land in
[CHANGELOG.md](CHANGELOG.md).

- **Severity**: High (memory-safety / crash reachable normally) · Medium
  (crash needs unusual input) · Low (cosmetic / by-design).
- **Status**: Open (unfixed) · By-design · Not-a-bug · Retired (the component
  containing the bug was removed; kept for the record).

> **2026-07-15 — custom guest OS removed.** The bare-metal guest kernel
> (`kernel.c`, `boot.s`, `linker.ld`, `extract_bin.py`) and the daemon's
> flat-binary boot mode were removed; the hypervisor now boots Linux only.
> Entries that lived entirely in that code — BUG-001, BUG-005 through BUG-008,
> and the flat-mode notes — are marked **Retired** below. They document real
> defects that existed while the component did; nothing about them was fixed,
> the code simply no longer ships.

Each entry: where it lives, how to reproduce, what actually happens, and — for
open bugs — a fix direction. Fixes move to [CHANGELOG.md](CHANGELOG.md) and the
entry here shrinks to a pointer. Otherwise this file is a record, not a to-do
list.

- BUG-001 and BUG-002 were found by the test harness (`tests/run_tests.sh`
  phase 7), which reports and does not fix.
- BUG-003 through BUG-008, and the notes that follow them, came out of a full
  source review on 2026-07-08. Where a claim is checkable against the built
  artifacts, the entry says how it was checked.

Most of what follows is latent: it doesn't fire today because the rest of the
code happens to be consistent with it. Those are worth writing down and not
worth stopping for. None of them are on the critical path for what this project
sets out to demonstrate, so they're recorded rather than chased.

---

## Open bugs

### BUG-001 — Oversized flat payload overflows guest RAM buffer
- **Severity:** High · **Status:** Retired 2026-07-15 (flat boot mode removed)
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
- **Repro:** `./hv_client linux/Image linux/initramfs 1 200000000` (~190 TB).
- **What happens:** the allocation fails, `host_mem` stays NULL, and the
  `memset` dereferences it → `SIGSEGV` in `__bzero ← main`,
  `KERN_INVALID_ADDRESS at 0x0`.
- **Fix direction:** check the `posix_memalign` return and reject with a
  message; optionally clamp `ram_mb` to a sane maximum.
- **Second, distinct path in the same lines:** `vm_mem_size_bytes = ram_mb *
  1024 * 1024` overflows `uint64_t` for `ram_mb >= 2^44`, producing a *small*
  allocation for a giant request. The subsequent `hv_vm_map` then exposes a
  guest RAM window far larger than the backing buffer. Check the multiply too.

### BUG-003 — `req->cores[]` read after the entry is freed
- **Status:** **Fixed** 2026-07-08. See the CHANGELOG. Reproduced under ASan as
  a `heap-use-after-free` in the redistributor-contiguity loop; the fix
  unpublishes a vCPU under `vm_mu` before destroying it, and has core 0 snapshot
  the topology instead of walking `req->cores[]` unlocked. Kept here as a
  numbering placeholder so BUG-004…008 don't shift.

### BUG-004 — Dashboard slots are claimed but never released
- **Severity:** Low · **Status:** Open
- **Where:** `hv_daemon.c`, `active_clients[]`. `.active` is assigned `1` at
  ~lines 486 and 758 and is never assigned `0` anywhere in the file. The only
  reset is the one-shot `memset` at startup (~line 1037).
- **Repro:** boot and tear down VMs until 64 vCPU threads have existed in total
  (64 sequential 1-core VMs, or 8 × 8-core), then boot one more.
- **What happens:** the slot-claim scan finds no free entry, so the daemon
  answers `Server full.` until it is restarted. Rows for terminated vCPUs also
  keep rendering, because the display loop tests only `.active` while teardown
  merely sets `status = "Terminated"`. Not reachable in any normal session — a
  daemon typically hosts a handful of VMs and then exits.
- **Fix direction:** clear `.active` at teardown under `stats_mutex`, alongside
  the existing `update_status(slot, "Terminated")`.

### BUG-005 — `kmain()` receives `phys_base + 0x1000`
- **Severity:** Low (cosmetic; nothing downstream breaks) · **Status:** Retired 2026-07-15 (`boot.s` removed)
- **Where:** `boot.s`. Line 11 computes `adr x2, _start`; line 19 overwrites
  `x2` with `adr x2, vector_table` before `bl _kmain` on line 22. The daemon
  passes `x0=core_id`, `x1=arg0`, `x2=arg1`, `x3=ram_size` and not the base, so
  `boot.s` is the only source of it.
- **Repro:** `otool -tvV kernel.macho | head -12`:
  ```
  0000000100000804  adr  x2, #-4      ; _start       = 0x100000800
  000000010000080c  adr  x2, #2036    ; vector_table = 0x100001000
  0000000100000814  bl   _kmain       ; x2 = base + 0x1000
  ```
  Or boot any flat VM and read `meminfo`: the reported base is 4 KB high.
- **What happens:** `kmain(core_id, ram_size, phys_base)` gets the vector-table
  address, so `meminfo`'s "Base Address", `heap_start` and `heap_end` all sit
  4 KB high. The shell's 64 KB stack reservation is effectively 60 KB. Nothing
  breaks: `init_mmu`'s `gb_index = phys_base >> 30` washes the skew out of the
  page tables, and the 256 KB `heap_start` offset absorbs the rest.
- **Fix direction:** worth knowing the trap before touching this. Simply
  preserving `adr x2, _start` yields `phys_base + 0x800`, which is *also* not
  the base — `_start` lives at flat offset `0x800`, behind the Mach-O header
  that `extract_bin.py` branches over. Either derive it as `&_start - 0x800`, or
  have `hv_daemon.c` pass `phys_base` in a spare register and drop the `adr`.
- Related: this is the 4 KB the amended NR-001 below discusses.

### BUG-006 — The guest kernel depends on being built at `-O0`
- **Severity:** Low (build configuration) · **Status:** Retired 2026-07-15 (`kernel.c` removed)
- **Where:** `kernel.c` + `Makefile:17`, which passes no `-O` flag.
- **Repro:** add `-O2` to the `kernel.o` compile line and `make`.
- **What happens:** two independent things, both currently masked by `-O0`.
  1. `sleep_ticks()` (~line 293) spins on `task_sleep_ticks[current_task]`
     waiting for the IRQ handler to decrement it. Neither `task_sleep_ticks[]`
     nor `current_task` is `volatile`, and `yield()` (~line 230) is
     `__asm__ volatile("svc #0")` with no `"memory"` clobber. Nothing stops the
     compiler hoisting the load out of the loop, which would hang the shell.
     (At `-O0`, clang re-loads both from memory each iteration.)
  2. `-ffreestanding` does not imply `-fno-builtin`. At `-O2` clang
     idiom-recognises the zeroing loops in `init_mmu()` (~line 195) and
     `init_task()` (~line 388) into calls to `memset`, which this kernel never
     defines → link failure.
- **Fix direction:** if the kernel ever needs optimising, mark
  `task_sleep_ticks[]` and `current_task` `volatile`, add `: : : "memory"` to
  `yield()`, and pass `-fno-builtin` (or define `memset`). Until then `-O0` is a
  perfectly reasonable choice for a kernel this size.

### BUG-007 — Flat-guest SMP is unimplemented, not just unsynchronized
- **Severity:** Low (the feature isn't finished) · **Status:** Retired 2026-07-15 (flat boot mode removed)
- **Where:** `kernel.c`, `kmain()`. The daemon will create up to `MAX_CORES` (8)
  vCPUs for a flat guest and passes `core_id` in `x0`, but `kmain` ignores
  `core_id` entirely.
- **Repro:** `./hv_client client_ckernel.bin 0 0 4 128`
- **What happens:** every core runs `init_heap()`, races in `init_mmu()` to bump
  `heap_current` for its own L1 table, prints the welcome banner, spawns its own
  idle task (`num_tasks++`, unsynchronized), and enters the same shell loop on
  the same socket. `task_*[]`, `heap_*`, `num_tasks` and `current_task` are
  shared globals with no locks, no atomics and no barriers. Flat guests are
  effectively single-core; real SMP lives in the Linux path.
- **Also:** `hv_daemon.c:816` gives core *N* a stack at `top - N*64KB`, and
  nothing checks that `num_cores * 64KB` fits in `ram_mb`. With `ram_mb = 1` and
  8 cores, core 7's stack would start below `phys_base`.
- **Fix direction:** either gate everything but the scheduler on `core_id == 0`,
  or reject `num_cores > 1` for `BOOT_MODE_FLAT` and be explicit that flat
  guests are uniprocessor.

### BUG-008 — CLI `arg1`/`arg2` never reach the guest
- **Severity:** Low · **Status:** Retired 2026-07-15 (the CLI arguments were removed with the flat boot mode)
- **Where:** `hv_daemon.c:807-808` writes them to `x1` and `x2`, while
  `README.md` documents them as landing in `x0` and `x1`. Moot either way:
  `boot.s:10` (`mov x1, x3`) overwrites `arg0` and `boot.s:11`
  (`adr x2, _start`) overwrites `arg1`, both before `bl _kmain`.
- **Repro:** `./hv_client client_ckernel.bin 111 222 1 64` — the guest has no
  way to observe either value.
- **Fix direction:** pick one. Either pass them somewhere `boot.s` preserves and
  correct the README's register names, or drop the two arguments from the CLI.

---

## Notes — latent, cosmetic, or working by construction

None of these fire today. Each is a case where the code would be wrong if
something else changed, and the something else hasn't. Written down so the next
person doesn't have to rediscover them, not because they need attention.

*(2026-07-15: the notes that lived in `kernel.c`, `boot.s`, `extract_bin.py`,
`linker.ld`, or the daemon's flat-mode exit loop are retired with those files —
that's every entry below except the `fdt_prop_cells`, `uart_spi`,
`SYSTEM_RESET`, and `busy_time_ns` ones, which are still in the code.)*

- **Flat-mode `WFI` would spin forever.** `hv_daemon.c:913` handles `ec == 0x01`
  as a no-op and never calls `advance_pc`, so a flat guest executing a real
  `WFI` would re-execute it indefinitely. Doesn't arise: `kernel.c:565` idles
  with `hvc #99`.
- **The legacy MMIO path has no `srt != 31` guard**, where the Linux path does
  (`hv_daemon.c:923, 944` vs `:690, 694`). Register 31 encodes `xzr`, and
  `HV_REG_X0 + 31 == HV_REG_PC`, so `str wzr, [uart]` would print the PC and a
  load into `wzr` would overwrite it. Doesn't arise: `kernel.c` never emits the
  `xzr` form.
- **The guest maps its UART as Normal write-back cacheable, not Device.**
  `kernel.c:207` sets `AttrIndx = 0`, selecting `MAIR` Attr0 = `0xFF`. Attr1 is
  defined as Device-nGnRnE (`kernel.c:178`) and unused. Correct in practice only
  because guest-physical `0x100000000` has no stage-2 mapping, so every access
  faults out before a cache line can fill. Note that C-level `volatile` would not
  save this if the page were ever backed.
- **`tasks` overwrites the dashboard's memory figure.** `kernel.c:470-472`
  issues `hvc #5` with `x0 = num_tasks`, but `hvc #5` is *report RAM usage*
  (`hv_daemon.c:888`), so typing `tasks` makes the dashboard show the guest heap
  as `num_tasks` bytes. Looks like a copy-paste from `report_ram_usage()`.
- **`hvc #3` is issued twice per timer tick**, once in `boot.s:183` and again in
  `kernel.c:251`. Idempotent; costs one extra VM exit per tick.
- **Non-SVC synchronous faults loop rather than halt.** `handle_sync()`
  (`kernel.c:237-247`) reports any non-`0x15` ESR via `hvc #42`, then falls
  through to `schedule()` and `eret`s back to the faulting instruction. A real
  data abort produces an endless `[GUEST DEBUG] ESR=0x...` stream instead of a
  clean stop. (`(esr >> 26)` is also unmasked by `0x3f`, harmless today.)
- **`busy_time_ns` is accumulated but never read.** Two `clock_gettime` calls
  bracket every `hv_vcpu_run` to maintain it; the monitor thread zeroes it and
  derives CPU% as `100% - idle%` instead. A flat guest that never issues
  `hvc #99` therefore shows 100%.
- **`uart_spi` hardcodes the SPI base.** `hv_daemon.c:583` computes
  `req->uart_intid - 32`, while `:1136` derives `uart_intid` from the *queried*
  `gic_spi_base`. They agree while that query returns 32, which it does.
- **`SYSTEM_RESET` powers off rather than resetting** (`hv_daemon.c:350-354`).
  The printed message says so; the PSCI return code claims success.
- **`fdt_prop_cells` silently drops `n > 32`** (`fdt.c:103`) — no error, no
  truncation. Pinned by a unit test rather than changed.
- **`linker.ld` is unused.** `Makefile:18` never passes `-T`, and Apple's `ld64`
  doesn't accept GNU linker scripts; its ELF section names would match nothing in
  a Mach-O link, and the real link base is `0x100000000`, not the `0x80000000`
  the file names. The kernel runs at `0x80000000` regardless because it is
  position-independent by construction — `nreloc == 0` in every section.
- **`extract_bin.py` doesn't accept `__DATA_CONST`.** Not emitted by the current
  `-static` link; would matter if the guest gained a `const` pointer table.

---

## Limitations (by design, not crashes)

### LIM-001 — One Linux VM per daemon; boot on a fresh daemon
- **Severity:** Low · **Status:** By-design
- The in-kernel GIC hands out redistributor frames in vCPU **creation order**
  and never reclaims them. A Linux VM needs its frames contiguous; the daemon
  verifies this and, if they aren't, refuses to boot with "Non-contiguous GIC
  redistributors" (a graceful rejection, not a crash). Practically: boot each
  Linux VM on a freshly started daemon, and run only one Linux VM at a time (it
  owns the GIC distributor).

### LIM-002 — Client/daemon wire protocol is lockstep
- **Severity:** Low · **Status:** By-design
- The 784-byte wire protocol has no version field. A mismatched `hv_client` /
  `hv_daemon` pair cannot communicate; the daemon replies with a hint and
  closes the connection. Rebuild both with `make`.

---

## Investigated — not a bug

### NR-001 — "Second sequential flat VM corrupts the first"
- **Status:** Not-a-bug (verified 2026-07-07; evidence corrected 2026-07-08)
- Earlier notes claimed a second flat VM loaded at a higher physical base would
  write its heap into the first VM's region because the guest hardcodes base
  `0x80000000`. **This is false in the current code.** The base is computed
  PC-relatively and passed to `kmain(core_id, ram_size, phys_base)`. A second VM
  keeps its heap entirely within its own window, with zero data aborts. **The
  conclusion stands — do not re-open without a fresh reproduction.**
- **Footnote on the evidence.** The original entry cited `Base Address :
  0x84001000` for a VM based at `0x84000000`. That trailing `0x1000` isn't
  rounding or a heap offset — it's BUG-005 above, where `boot.s` clobbers `x2`
  with the vector-table address before calling `kmain`. Worth noting only so the
  two entries don't look like they contradict each other. The heap-corruption
  claim was disproven by the heap staying in `0x84xxxxxx` and the abort count
  being zero, neither of which depends on that number.

---

## Maintaining this file
- Add open bugs as `BUG-00N` with repro + where + what-happens; move them to the
  CHANGELOG `Fixed` section (and delete or mark them here) once resolved.
- Record disproven claims under "Investigated — not a bug" so they aren't
  re-litigated — several past "confirmed" diagnoses in this project turned out
  to be wrong when checked against the source.
