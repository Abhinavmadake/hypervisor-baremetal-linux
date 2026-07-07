#!/bin/bash
# Fetch a tiny Linux (Alpine's aarch64 "virt" kernel + BusyBox initramfs)
# and unpack it into linux/ ready for:  ./hv_client --linux linux/Image linux/initramfs
set -e

ALPINE_VERSION="${ALPINE_VERSION:-latest-stable}"
BASE="https://dl-cdn.alpinelinux.org/alpine/${ALPINE_VERSION}/releases/aarch64/netboot"

mkdir -p linux
echo "[get_linux] Downloading Alpine (${ALPINE_VERSION}) virt kernel + initramfs..."
curl -fL --progress-bar -o linux/vmlinuz-virt   "${BASE}/vmlinuz-virt"
curl -fL --progress-bar -o linux/initramfs      "${BASE}/initramfs-virt"

# arm64 kernels ship as raw Image, gzip-compressed Image, or an EFI zboot
# (PE wrapper around a compressed Image). The boot protocol needs the raw
# Image, so unwrap whatever we got.
echo "[get_linux] Extracting raw arm64 Image..."
python3 - <<'EOF'
import gzip, lzma, struct, sys

data = open("linux/vmlinuz-virt", "rb").read()

def decompress(payload, comp):
    if comp == "gzip":
        return gzip.decompress(payload)
    if comp in ("xz", "lzma"):
        return lzma.decompress(payload)
    sys.exit(f"[get_linux] ERROR: unsupported kernel compression: {comp!r}")

if data[:2] == b"MZ" and data[4:8] == b"zimg":
    # EFI zboot: payload offset/size at 0x08/0x0C, compression name at 0x18.
    off, size = struct.unpack_from("<II", data, 8)
    comp = data[0x18:0x38].split(b"\0")[0].decode()
    raw = decompress(data[off:off + size], comp)
elif data[:2] == b"\x1f\x8b":
    raw = gzip.decompress(data)
else:
    raw = data

if raw[0x38:0x3C] != b"ARM\x64":
    sys.exit("[get_linux] ERROR: extracted kernel lacks the ARM64 Image magic")
open("linux/Image", "wb").write(raw)
EOF

# Sanity-check the arm64 Image magic "ARM\x64" at offset 0x38.
img_magic=$(od -An -tx1 -j 56 -N 4 linux/Image | tr -d ' ')
if [ "$img_magic" != "41524d64" ]; then
    echo "[get_linux] ERROR: linux/Image lacks the ARM64 magic (got: $img_magic)." >&2
    exit 1
fi

echo ""
echo "[get_linux] Ready:"
ls -lh linux/Image linux/initramfs | awk '{print "   " $9 "  (" $5 ")"}'
echo ""
echo "Boot it with:"
echo "   ./hv_client --linux linux/Image linux/initramfs"
