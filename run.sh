#!/bin/bash
set -e

echo ""
echo "  ╔══════════════════════════════════════════════╗"
echo "  ║   Bare-Metal macOS Hypervisor (Apple Silicon) ║"
echo "  ╚══════════════════════════════════════════════╝"
echo ""

# Build
echo "[1/3] Building..."
make -s
echo "      Done."

# Kill any stale daemon
echo "[2/3] Cleaning up old daemon..."
pkill -f hv_daemon 2>/dev/null || true
sleep 0.5

# Launch daemon
PROJECT_DIR=$(pwd)
echo "[3/3] Launching Hypervisor Daemon in new terminal..."
osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_daemon"'
sleep 2
echo "      Daemon is ready."

echo ""
echo "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
if [ ! -f linux/Image ] || [ ! -f linux/initramfs ]; then
    echo "  Tiny Linux not downloaded yet — fetching Alpine..."
    ./get_linux.sh
fi
read -p "  RAM size in MB (default: 512): " ram_size
ram_size=${ram_size:-512}
read -p "  Number of CPUs (default: 1): " num_cpus
num_cpus=${num_cpus:-1}
echo ""
echo "  Booting Linux with ${num_cpus} CPU(s) and ${ram_size} MB RAM..."
echo "  (Inside the console, press Ctrl-] to detach and stop the VM.)"
osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client linux/Image linux/initramfs '"$num_cpus"' '"$ram_size"'"'

echo ""
