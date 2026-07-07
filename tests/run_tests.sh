#!/bin/bash
# ===========================================================================
# Comprehensive test harness for the bare-metal macOS hypervisor.
#
#   - builds the project
#   - runs pure-logic unit tests (fdt / Image loader / PL011)
#   - exercises the client argument parser
#   - fuzzes the daemon's wire-protocol validation with malformed requests
#   - boots the legacy flat kernel (shell, preemption, core-count clamp)
#   - boots real Linux (single core + SMP via PSCI) if the GIC is available
#   - runs robustness probes that are *expected* to stress latent bugs
#
# Policy: this harness NEVER edits project source. When the daemon crashes
# or misbehaves it is reported (with exit signal + macOS crash report path)
# and the run continues on a fresh daemon.
#
# Usage:  tests/run_tests.sh            # full suite
#         SKIP_LINUX=1 tests/run_tests.sh
#         SKIP_ROBUSTNESS=1 tests/run_tests.sh
# ===========================================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TESTS="$ROOT/tests"
cd "$ROOT" || { echo "cannot cd to project root"; exit 2; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/hvtest.XXXXXX")"
DAEMON_LOG="$WORK/daemon.log"
SOCK="/tmp/hv_daemon.sock"

PASS=0; FAIL=0; CRASH=0; SKIP=0
FAILED=(); CRASHED=()

# -------- pretty printers --------------------------------------------------
c_g=$'\033[32m'; c_r=$'\033[31m'; c_m=$'\033[35m'; c_y=$'\033[33m'; c_b=$'\033[1m'; c_0=$'\033[0m'
hdr()  { printf '\n%s========== %s ==========%s\n' "$c_b" "$*" "$c_0"; }
ok()   { PASS=$((PASS+1));  printf '  %sPASS%s  %s\n' "$c_g" "$c_0" "$1"; }
bad()  { FAIL=$((FAIL+1));  FAILED+=("$1"); printf '  %sFAIL%s  %s\n' "$c_r" "$c_0" "$1"; [ $# -gt 1 ] && printf '        %s\n' "$2"; }
crash(){ CRASH=$((CRASH+1)); CRASHED+=("$1"); printf '  %sCRASH%s %s\n' "$c_m" "$c_0" "$1"; [ $# -gt 1 ] && printf '        %s\n' "$2"; }
skip() { SKIP=$((SKIP+1));  printf '  %sSKIP%s  %s\n' "$c_y" "$c_0" "$1"; [ $# -gt 1 ] && printf '        %s\n' "$2"; }
note() { printf '        %s\n' "$*"; }

strip_ansi(){ sed $'s/\033\\[[0-9;?]*[a-zA-Z]//g' ; }

# grep helper (binary-safe): does $2 (a file) contain literal string $1 ?
has() { grep -qaF -- "$1" "$2" 2>/dev/null; }

# assert a literal string is present in a file
expect() { # name, needle, file
    if has "$2" "$3"; then ok "$1"
    else
        bad "$1" "expected: \"$2\""
        printf '        --- last output (%s) ---\n' "$(basename "$3")"
        tail -c 1200 "$3" 2>/dev/null | strip_ansi | tail -8 | sed 's/^/        | /'
    fi
}

# -------- daemon lifecycle -------------------------------------------------
DAEMON_PID=""
GIC_READY=0

start_daemon() {
    pkill -x hv_daemon 2>/dev/null
    sleep 0.4
    rm -f "$SOCK"
    : > "$DAEMON_LOG"
    ./hv_daemon >>"$DAEMON_LOG" 2>&1 &
    DAEMON_PID=$!
    local i
    for i in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
    # The daemon prints "GICv3 ready" at startup, but its stdout is fully
    # buffered when redirected to a file, so poll rather than sampling once.
    GIC_READY=0
    for i in $(seq 1 20); do
        if has "GICv3 ready" "$DAEMON_LOG"; then GIC_READY=1; break; fi
        sleep 0.1
    done
}

daemon_alive() { [ -n "$DAEMON_PID" ] && kill -0 "$DAEMON_PID" 2>/dev/null; }

stop_daemon() {
    [ -n "$DAEMON_PID" ] && kill "$DAEMON_PID" 2>/dev/null
    [ -n "$DAEMON_PID" ] && wait "$DAEMON_PID" 2>/dev/null
    DAEMON_PID=""
}

new_daemon() { stop_daemon; start_daemon; }

CR_BASE=""
cr_baseline() { CR_BASE=$(ls -t "$HOME"/Library/Logs/DiagnosticReports/hv_daemon-*.ips 2>/dev/null | head -1); }

collect_crash_report() {
    # macOS writes the .ips a few seconds after the crash; wait for a report
    # newer than the pre-probe baseline, then summarise its real faulting
    # frames rather than guessing the mechanism.
    local latest="" i
    for i in $(seq 1 16); do
        latest=$(ls -t "$HOME"/Library/Logs/DiagnosticReports/hv_daemon-*.ips 2>/dev/null | head -1)
        [ -n "$latest" ] && [ "$latest" != "$CR_BASE" ] && break
        latest=""; sleep 0.5
    done
    if [ -n "$latest" ]; then
        note "crash report: $latest"
        python3 - "$latest" <<'PY' 2>/dev/null | sed 's/^/        | /'
import json, sys
try:
    body = json.loads(open(sys.argv[1]).read().split("\n", 1)[1])
    ft = body.get("faultingThread", 0); exc = body.get("exception", {})
    imgs = body["usedImages"]; th = body["threads"][ft]
    print("%s/%s %s" % (exc.get("type"), exc.get("signal"), exc.get("subtype", "")))
    for fr in th.get("frames", [])[:4]:
        nm = imgs[fr["imageIndex"]].get("name", "?")
        print("  %s: %s" % (nm, fr.get("symbol", "+0x%x" % fr.get("imageOffset", 0))))
except Exception as e:
    print("could not parse crash report:", e)
PY
    else
        note "no fresh crash report yet (macOS may still be writing it)"
    fi
}

# Verify the daemon survived a test that should NOT have killed it.
assert_alive() { # test-name
    if daemon_alive; then return 0; fi
    local code; wait "$DAEMON_PID" 2>/dev/null; code=$?
    crash "$1 — daemon died (exit $code; 139=SIGSEGV 134=SIGABRT)"
    collect_crash_report
    DAEMON_PID=""
    start_daemon    # bring the daemon back for subsequent tests
    return 1
}

# -------- scripted interactive client --------------------------------------
# $1 wall-clock cap (s), $2 generator fn (feeds stdin), $3 output file, rest = client argv
pipe_client() {
    local cap="$1" gen="$2" out="$3"; shift 3
    : > "$out"
    # 2>/dev/null on the generator: it keeps typing after the guest powers
    # off and the client has gone, which would otherwise spam "broken pipe".
    { "$gen" 2>/dev/null; } | ./hv_client "$@" >"$out" 2>&1 &
    local cpid=$! waited=0
    while kill -0 "$cpid" 2>/dev/null; do
        sleep 1; waited=$((waited+1))
        [ "$waited" -ge "$cap" ] && { kill "$cpid" 2>/dev/null; break; }
    done
    wait "$cpid" 2>/dev/null
    pkill -x hv_client 2>/dev/null
}

# stdin generators (timed keystrokes into the guest console)
gen_legacy_basic(){ sleep 2; printf 'help\n'; sleep 1; printf 'meminfo\n'; sleep 1; printf 'malloc\n'; sleep 1; printf 'halt\n'; sleep 2; }
gen_legacy_runA(){  sleep 2; printf 'run A\n'; sleep 3; printf 'halt\n'; sleep 2; }
gen_legacy_halt(){  sleep 2; printf 'halt\n'; sleep 2; }
gen_linux(){        sleep 12; printf '\n'; sleep 1; printf 'uname -a\n'; sleep 3; printf 'poweroff -f\n'; sleep 2; printf 'poweroff -f\n'; sleep 4; }
gen_linux_smp(){    sleep 12; printf '\n'; sleep 1; printf 'nproc\n'; sleep 2; printf 'poweroff -f\n'; sleep 2; printf 'poweroff -f\n'; sleep 4; }

cleanup(){ stop_daemon; pkill -x hv_client 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT INT TERM

# ===========================================================================
printf '%shv_project test harness%s\n' "$c_b" "$c_0"
printf 'root: %s\nwork: %s\n' "$ROOT" "$WORK"

# ---------------------------------------------------------------------------
hdr "Phase 0 — build"
if make -s >"$WORK/build.log" 2>&1; then
    ok "make (daemon + client + guest kernel + sign)"
else
    bad "make failed — cannot test binaries" "see $WORK/build.log"
    tail -20 "$WORK/build.log" | sed 's/^/        | /'
    echo; printf 'Aborting: build is required.\n'; exit 1
fi
for b in hv_daemon hv_client client_ckernel.bin; do
    [ -f "$ROOT/$b" ] && ok "artifact present: $b" || bad "missing artifact: $b"
done

# ---------------------------------------------------------------------------
hdr "Phase 1 — unit tests (pure logic, no Hypervisor.framework)"
if clang -Wall -I"$ROOT" -o "$WORK/unit_tests" \
        "$TESTS/unit_tests.c" "$ROOT/linux_guest.c" "$ROOT/fdt.c" 2>"$WORK/unit_build.log"; then
    ok "unit tests compiled"
    if "$WORK/unit_tests" "$WORK" >"$WORK/unit_run.log" 2>&1; then
        ok "unit tests: all checks passed"
        grep -E 'unit tests:|== ' "$WORK/unit_run.log" | sed 's/^/        | /'
    else
        bad "unit tests reported failures" "full log: $WORK/unit_run.log"
        grep -E '\[FAIL\]|unit tests:' "$WORK/unit_run.log" | sed 's/^/        | /'
    fi
else
    bad "unit tests failed to compile" "see $WORK/unit_build.log"
    tail -15 "$WORK/unit_build.log" | sed 's/^/        | /'
fi

# ---------------------------------------------------------------------------
hdr "Phase 2 — client argument handling (no daemon)"
"$ROOT/hv_client" >"$WORK/c1.log" 2>&1; expect "no args -> usage" "Usage:" "$WORK/c1.log"
"$ROOT/hv_client" --linux >"$WORK/c2.log" 2>&1; expect "--linux with no image -> usage" "Usage:" "$WORK/c2.log"
"$ROOT/hv_client" /nope/nope.bin >"$WORK/c3.log" 2>&1; expect "nonexistent payload -> invalid path" "Invalid path" "$WORK/c3.log"
"$ROOT/hv_client" --linux /nope/vmlinuz >"$WORK/c4.log" 2>&1; expect "--linux nonexistent image -> invalid path" "Invalid path" "$WORK/c4.log"
# client with no daemon running -> connect failure
pkill -x hv_daemon 2>/dev/null; sleep 0.3; rm -f "$SOCK"
"$ROOT/hv_client" "$ROOT/client_ckernel.bin" >"$WORK/c5.log" 2>&1; expect "no daemon -> connect failure" "Is it running" "$WORK/c5.log"

# ---------------------------------------------------------------------------
hdr "Phase 3 — wire-protocol validation & robustness (malformed requests)"
start_daemon
[ "$GIC_READY" = 1 ] && note "daemon reports: $(grep -aF 'GICv3 ready' "$DAEMON_LOG" | strip_ansi | head -1)" \
                     || note "GIC not available on this host — Linux boot tests will be skipped"

python3 "$TESTS/raw_proto.py" raw 100 >"$WORK/p_trunc.log" 2>&1
expect "truncated request (<800B) rejected" "Bad request" "$WORK/p_trunc.log"
assert_alive "truncated request"

python3 "$TESTS/raw_proto.py" raw 0 >"$WORK/p_empty.log" 2>&1
assert_alive "empty connect (0 bytes)" && ok "empty connect handled without wedging accept loop"

python3 "$TESTS/raw_proto.py" raw 900 0 >"$WORK/p_over.log" 2>&1
expect "oversized flat req, empty path -> open failure" "Failed to open payload" "$WORK/p_over.log"
assert_alive "oversized request, empty payload"

python3 "$TESTS/raw_proto.py" linux "$ROOT/linux/Image" - 1 64 >"$WORK/p_ram.log" 2>&1
expect "Linux RAM below floor rejected" "at least 192 MB" "$WORK/p_ram.log"
assert_alive "Linux ram<192"

python3 "$TESTS/raw_proto.py" linux "/nope/vmlinuz" - 1 256 >"$WORK/p_nok.log" 2>&1
expect "Linux missing kernel rejected" "Cannot read kernel" "$WORK/p_nok.log"
assert_alive "Linux missing kernel"

python3 "$TESTS/raw_proto.py" linux "$ROOT/linux/Image" "/nope/initrd" 1 256 >"$WORK/p_noi.log" 2>&1
expect "Linux missing initrd rejected" "Cannot read initrd" "$WORK/p_noi.log"
assert_alive "Linux missing initrd"

# >= 64 bytes (so it clears the header-size read) but with no ARM64 magic.
head -c 128 /dev/zero > "$WORK/notimage.bin"
python3 "$TESTS/raw_proto.py" linux "$WORK/notimage.bin" - 1 256 >"$WORK/p_magic.log" 2>&1
expect "non-Image kernel rejected (bad magic)" "no ARM64 Image magic" "$WORK/p_magic.log"
assert_alive "Linux bad magic"

head -c 4096 /dev/urandom | gzip -c > "$WORK/k.gz"
python3 "$TESTS/raw_proto.py" linux "$WORK/k.gz" - 1 256 >"$WORK/p_gz.log" 2>&1
expect "gzip kernel rejected with guidance" "gzip-compressed" "$WORK/p_gz.log"
assert_alive "Linux gzip kernel"

# ---------------------------------------------------------------------------
hdr "Phase 4 — legacy flat kernel (shell, preemption, core-count clamp)"
new_daemon
pipe_client 15 gen_legacy_basic "$WORK/l_basic.log" "$ROOT/client_ckernel.bin" 0 0 1 128
expect "legacy boots (1 vcpu banner)"      "Booting up with 1 VCPUs" "$WORK/l_basic.log"
expect "legacy 'help' lists commands"      "Available commands"      "$WORK/l_basic.log"
expect "legacy 'meminfo' prints layout"    "System Memory (Physical)" "$WORK/l_basic.log"
expect "legacy 'malloc' allocates"         "Allocated 1024 bytes"     "$WORK/l_basic.log"
expect "legacy 'halt' shuts down"          "System halted. Goodbye!"  "$WORK/l_basic.log"
assert_alive "legacy basic shell"

pipe_client 15 gen_legacy_runA "$WORK/l_runa.log" "$ROOT/client_ckernel.bin" 0 0 1 128
expect "legacy 'run A' starts task"        "Started Task A" "$WORK/l_runa.log"
expect "legacy Task A runs (preemption)"   "Task A running" "$WORK/l_runa.log"
assert_alive "legacy run A"

pipe_client 12 gen_legacy_halt "$WORK/l_clamp.log" "$ROOT/client_ckernel.bin" 0 0 99 64
expect "core count >MAX clamped to 1"      "Booting up with 1 VCPUs" "$WORK/l_clamp.log"
assert_alive "legacy core clamp (99->1)"

pipe_client 15 gen_legacy_halt "$WORK/l_smp.log" "$ROOT/client_ckernel.bin" 0 0 4 128
expect "legacy 4-core banner"              "Booting up with 4 VCPUs" "$WORK/l_smp.log"
assert_alive "legacy 4 cores"

# ---------------------------------------------------------------------------
hdr "Phase 5 — real Linux boot (fresh daemon per boot for a clean GICR layout)"
if [ "${SKIP_LINUX:-0}" = 1 ]; then
    skip "Linux boot tests (SKIP_LINUX=1)"
elif [ ! -f "$ROOT/linux/Image" ] || [ ! -f "$ROOT/linux/initramfs" ]; then
    skip "Linux boot tests" "linux/Image or linux/initramfs missing — run ./get_linux.sh"
else
    new_daemon
    if [ "$GIC_READY" != 1 ]; then
        skip "Linux boot tests" "in-kernel GICv3 unavailable (needs macOS 15+)"
    else
        pipe_client 45 gen_linux "$WORK/lx1.log" --linux "$ROOT/linux/Image" "$ROOT/linux/initramfs" 1 512
        expect "daemon announces Linux boot"        "Linux boot:"          "$WORK/lx1.log"
        expect "kernel reaches our machine model"   "macos-hv-virt"        "$WORK/lx1.log"
        if has "Guest powered off" "$WORK/lx1.log" || has "torn down" "$WORK/lx1.log"; then
            ok "Linux reaches userspace and powers off via PSCI"
        else
            bad "Linux did not confirm clean poweroff (timing?)" "checked for 'Guest powered off' / 'torn down'"
            tail -c 1500 "$WORK/lx1.log" | strip_ansi | tail -10 | sed 's/^/        | /'
        fi
        assert_alive "Linux 1-core boot"

        new_daemon
        pipe_client 45 gen_linux_smp "$WORK/lx2.log" --linux "$ROOT/linux/Image" "$ROOT/linux/initramfs" 2 512
        expect "SMP: daemon announces 2 vcpus"      "Linux boot: 2 vcpu"   "$WORK/lx2.log"
        if has "Booted secondary processor" "$WORK/lx2.log"; then
            ok "SMP: secondary CPU booted via PSCI CPU_ON"
        else
            bad "SMP secondary did not come online" "checked for 'Booted secondary processor'"
            tail -c 1500 "$WORK/lx2.log" | strip_ansi | tail -10 | sed 's/^/        | /'
        fi
        assert_alive "Linux 2-core SMP boot"
    fi
fi

# ---------------------------------------------------------------------------
hdr "Phase 6 — concurrency (two flat VMs on one daemon)"
new_daemon
gen_legacy_halt | ./hv_client "$ROOT/client_ckernel.bin" 0 0 1 64 >"$WORK/co_a.log" 2>&1 &
capa=$!
sleep 0.5
gen_legacy_halt | ./hv_client "$ROOT/client_ckernel.bin" 0 0 1 64 >"$WORK/co_b.log" 2>&1 &
capb=$!
wait "$capa" 2>/dev/null; wait "$capb" 2>/dev/null
pkill -x hv_client 2>/dev/null
if has "Booting up" "$WORK/co_a.log" && has "Booting up" "$WORK/co_b.log"; then
    ok "two flat VMs booted concurrently on one daemon"
else
    bad "concurrent flat VMs did not both boot"
    note "A: $(strip_ansi <"$WORK/co_a.log" | tr -d '\r' | grep -m1 Booting)"
    note "B: $(strip_ansi <"$WORK/co_b.log" | tr -d '\r' | grep -m1 Booting)"
fi
assert_alive "concurrent flat VMs"

# ---------------------------------------------------------------------------
hdr "Phase 7 — robustness probes (may expose latent daemon bugs)"
if [ "${SKIP_ROBUSTNESS:-0}" = 1 ]; then
    skip "robustness probes (SKIP_ROBUSTNESS=1)"
else
    note "These deliberately feed hostile input. A daemon crash here is a"
    note "REPORTED FINDING, not a harness error — the source is left untouched."

    # Probe A: flat payload far larger than the guest RAM window. The legacy
    # loader freads the whole file into a RAM-sized heap buffer with no bound.
    dd if=/dev/zero of="$WORK/big.bin" bs=1048576 count=8 2>/dev/null
    cr_baseline
    new_daemon
    python3 "$TESTS/raw_proto.py" flat "$WORK/big.bin" 0 0 1 1 >"$WORK/r_over.log" 2>&1
    sleep 1.0
    if daemon_alive; then
        ok "probe: 8MB flat payload into 1MB VM — daemon survived this run"
        note "root cause still present: the legacy loader freads the whole file into"
        note "a RAM-sized host_mem with no bound (hv_daemon.c main)."
    else
        wait "$DAEMON_PID" 2>/dev/null; code=$?
        crash "probe: 8MB flat payload into 1MB VM crashed the daemon" \
              "root cause: unbounded fread overflows host_mem (hv_daemon.c legacy loader); exit $code"
        collect_crash_report
        DAEMON_PID=""
    fi
    stop_daemon

    # Probe B: absurd RAM request. posix_memalign fails, host_mem stays NULL,
    # and the daemon memsets NULL before checking the result.
    cr_baseline
    new_daemon
    python3 "$TESTS/raw_proto.py" flat "$ROOT/client_ckernel.bin" 0 0 1 200000000 >"$WORK/r_ram.log" 2>&1
    sleep 1.0
    if daemon_alive; then
        ok "probe: ~190TB RAM request — daemon survived (alloc refused gracefully?)"
    else
        wait "$DAEMON_PID" 2>/dev/null; code=$?
        crash "probe: giant RAM request crashed the daemon" \
              "root cause: posix_memalign failure unchecked, then memset() on NULL host_mem (hv_daemon.c main); exit $code"
        collect_crash_report
        DAEMON_PID=""
    fi
    stop_daemon
fi

# ---------------------------------------------------------------------------
hdr "Summary"
printf '  %s%d passed%s   %s%d failed%s   %s%d crashed%s   %s%d skipped%s\n' \
    "$c_g" "$PASS" "$c_0" "$c_r" "$FAIL" "$c_0" "$c_m" "$CRASH" "$c_0" "$c_y" "$SKIP" "$c_0"
if [ "${#FAILED[@]}" -gt 0 ]; then
    printf '\n  %sFailures:%s\n' "$c_r" "$c_0"
    for t in "${FAILED[@]}"; do printf '    - %s\n' "$t"; done
fi
if [ "${#CRASHED[@]}" -gt 0 ]; then
    printf '\n  %sCrashes (reported, not fixed):%s\n' "$c_m" "$c_0"
    for t in "${CRASHED[@]}"; do printf '    - %s\n' "$t"; done
fi
echo
[ "$FAIL" -eq 0 ] && [ "$CRASH" -eq 0 ]
