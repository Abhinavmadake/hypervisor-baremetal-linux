#!/usr/bin/env python3
# ---------------------------------------------------------------------------
# Raw wire-protocol client for the hypervisor daemon.
#
# The real hv_client sanitises its arguments (realpath, clamps, defaults),
# so it cannot express the malformed / hostile requests we want to test the
# daemon against. This tool speaks the 800-byte wire protocol directly and
# prints whatever the daemon sends back, so the harness can assert on the
# daemon's validation and probe for crashes.
#
#   raw_proto.py flat   <path> <arg0> <arg1> <cores> <ram_mb>
#   raw_proto.py linux  <image> <initrd|-> <cores> <ram_mb> [cmdline...]
#   raw_proto.py raw    <nbytes> [fillbyte]      # send N bytes, then close
#
# Reads the daemon reply for a short window and echoes it to stdout.
# ---------------------------------------------------------------------------
import socket, struct, sys, time

SOCK_PATH = "/tmp/hv_daemon.sock"
WIRE_FMT  = "<256s256s256sQQQII"          # matches wire_req_t, exactly 800 bytes
assert struct.calcsize(WIRE_FMT) == 800, "wire format drifted from 800 bytes"

BOOT_FLAT, BOOT_LINUX = 0, 1


def build(payload=b"", initrd=b"", cmdline=b"", arg0=0, arg1=0,
          ram_mb=1, cores=1, mode=BOOT_FLAT):
    def enc(x):
        return x.encode() if isinstance(x, str) else x
    return struct.pack(WIRE_FMT, enc(payload)[:255], enc(initrd)[:255],
                       enc(cmdline)[:255], arg0, arg1, ram_mb, cores, mode)


def send(data, read_secs=1.5, half_close=False):
    """Send raw bytes, read the reply for read_secs, return it as text.

    half_close is only for the partial-handshake ('raw') case: it signals EOF
    so the daemon stops waiting for the rest of an 800-byte request and replies.
    Full boot requests must NOT half-close — in Linux mode the daemon's console
    reader treats a write-EOF as a client hangup and tears the VM down before
    the Image loader can report a content error.
    """
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.connect(SOCK_PATH)
    except OSError as e:
        print(f"[raw_proto] connect failed: {e}", file=sys.stderr)
        return 3
    s.sendall(data)
    if half_close:
        try:
            s.shutdown(socket.SHUT_WR)
        except OSError:
            pass
    s.settimeout(read_secs)
    out = b""
    deadline = time.time() + read_secs
    try:
        while time.time() < deadline:
            chunk = s.recv(4096)
            if not chunk:
                break
            out += chunk
    except (socket.timeout, OSError):
        pass
    finally:
        s.close()
    sys.stdout.write(out.decode(errors="replace"))
    sys.stdout.flush()
    return 0


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    cmd = argv[1]

    if cmd == "flat":
        # flat <path> <arg0> <arg1> <cores> <ram_mb>
        path = argv[2] if len(argv) > 2 else ""
        arg0 = int(argv[3], 0) if len(argv) > 3 else 0
        arg1 = int(argv[4], 0) if len(argv) > 4 else 0
        cores = int(argv[5], 0) if len(argv) > 5 else 1
        ram  = int(argv[6], 0) if len(argv) > 6 else 1
        return send(build(payload=path, arg0=arg0, arg1=arg1,
                          ram_mb=ram, cores=cores & 0xffffffff,
                          mode=BOOT_FLAT))

    if cmd == "linux":
        # linux <image> <initrd|-> <cores> <ram_mb> [cmdline...]
        image  = argv[2] if len(argv) > 2 else ""
        initrd = argv[3] if len(argv) > 3 else "-"
        initrd = "" if initrd == "-" else initrd
        cores  = int(argv[4], 0) if len(argv) > 4 else 1
        ram    = int(argv[5], 0) if len(argv) > 5 else 512
        cmd_ln = " ".join(argv[6:]) if len(argv) > 6 else "console=ttyAMA0 earlycon"
        return send(build(payload=image, initrd=initrd, cmdline=cmd_ln,
                          ram_mb=ram, cores=cores & 0xffffffff,
                          mode=BOOT_LINUX))

    if cmd == "raw":
        # raw <nbytes> [fillbyte]: send arbitrary bytes then close.
        n = int(argv[2], 0) if len(argv) > 2 else 0
        fill = int(argv[3], 0) if len(argv) > 3 else 0
        return send(bytes([fill & 0xff]) * n, half_close=True)

    print(f"[raw_proto] unknown command: {cmd}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
