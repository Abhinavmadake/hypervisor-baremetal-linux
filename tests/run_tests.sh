#!/bin/bash
# ===========================================================================
# Comprehensive test harness for the bare-metal macOS hypervisor.
#
#   - builds the project
#   - runs pure-logic unit tests (fdt / Image loader / PL011)
#   - exercises the client argument parser
#   - fuzzes the daemon's wire-protocol validation with malformed requests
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
    ok "make (daemon + client + sign)"
else
    bad "make failed — cannot test binaries" "see $WORK/build.log"
    tail -20 "$WORK/build.log" | sed 's/^/        | /'
    echo; printf 'Aborting: build is required.\n'; exit 1
fi
for b in hv_daemon hv_client; do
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
"$ROOT/hv_client" /nope/vmlinuz >"$WORK/c2.log" 2>&1; expect "nonexistent image -> invalid path" "Invalid path" "$WORK/c2.log"
"$ROOT/hv_client" "$ROOT/Makefile" /nope/initrd >"$WORK/c3.log" 2>&1; expect "nonexistent initrd -> invalid path" "Invalid path" "$WORK/c3.log"
# client with no daemon running -> connect failure
pkill -x hv_daemon 2>/dev/null; sleep 0.3; rm -f "$SOCK"
"$ROOT/hv_client" "$ROOT/Makefile" >"$WORK/c4.log" 2>&1; expect "no daemon -> connect failure" "Is it running" "$WORK/c4.log"

# ---------------------------------------------------------------------------
hdr "Phase 3 — wire-protocol validation & robustness (malformed requests)"
start_daemon
[ "$GIC_READY" = 1 ] && note "daemon reports: $(grep -aF 'GICv3 ready' "$DAEMON_LOG" | strip_ansi | head -1)" \
                     || note "GIC not available on this host — Linux boot tests will be skipped"

python3 "$TESTS/raw_proto.py" raw 100 >"$WORK/p_trunc.log" 2>&1
expect "truncated request (<784B) rejected" "Bad request" "$WORK/p_trunc.log"
assert_alive "truncated request"

python3 "$TESTS/raw_proto.py" raw 0 >"$WORK/p_empty.log" 2>&1
assert_alive "empty connect (0 bytes)" && ok "empty connect handled without wedging accept loop"

python3 "$TESTS/raw_proto.py" raw 900 0 >"$WORK/p_over.log" 2>&1
expect "oversized all-zero request rejected (ram floor)" "at least 192 MB" "$WORK/p_over.log"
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
hdr "Phase 4 — real Linux boot (fresh daemon per boot for a clean GICR layout)"
if [ "${SKIP_LINUX:-0}" = 1 ]; then
    skip "Linux boot tests (SKIP_LINUX=1)"
elif [ ! -f "$ROOT/linux/Image" ] || [ ! -f "$ROOT/linux/initramfs" ]; then
    skip "Linux boot tests" "linux/Image or linux/initramfs missing — run ./get_linux.sh"
else
    new_daemon
    if [ "$GIC_READY" != 1 ]; then
        skip "Linux boot tests" "in-kernel GICv3 unavailable (needs macOS 15+)"
    else
        pipe_client 45 gen_linux "$WORK/lx1.log" "$ROOT/linux/Image" "$ROOT/linux/initramfs" 1 512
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
        pipe_client 45 gen_linux_smp "$WORK/lx2.log" "$ROOT/linux/Image" "$ROOT/linux/initramfs" 2 512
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
hdr "Phase 5 — robustness probes (may expose latent daemon bugs)"
if [ "${SKIP_ROBUSTNESS:-0}" = 1 ]; then
    skip "robustness probes (SKIP_ROBUSTNESS=1)"
else
    note "These deliberately feed hostile input. A daemon crash here is a"
    note "REPORTED FINDING, not a harness error — the source is left untouched."

    # Probe: absurd RAM request. posix_memalign fails, host_mem stays NULL,
    # and the daemon memsets NULL before checking the result. The kernel path
    # only needs to pass the access() check — the crash happens before loading.
    head -c 128 /dev/zero > "$WORK/kern.stub"
    cr_baseline
    new_daemon
    python3 "$TESTS/raw_proto.py" linux "$WORK/kern.stub" - 1 200000000 >"$WORK/r_ram.log" 2>&1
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
