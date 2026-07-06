#!/bin/bash

# Exit immediately if a command exits with a non-zero status.
set -e

echo "============================================="
echo "   Building Bare-Metal macOS Hypervisor...   "
echo "============================================="
make

echo ""
echo "Cleaning up any old daemon instances..."
pkill -f hv_daemon || true

PROJECT_DIR=$(pwd)

# Launch the persistent Hypervisor Daemon Monitor in a new Terminal window
echo "-> Spawning Hypervisor Daemon Monitor window..."
osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_daemon"'

# Wait a brief moment for the daemon to start up and open its UNIX socket
sleep 2

while true; do
    echo ""
    echo "============================================="
    echo "        Hypervisor Demonstration Menu        "
    echo "============================================="
    echo "1) Single-Core MMIO (Virtual UART Device)"
    echo "2) 4-Core SMP (Symmetric Multiprocessing)"
    echo "3) OS Scheduler (Hardware IRQ Injection)"
    echo "4) Flexible Math (Inject Custom Arguments)"
    echo "5) Bare-Metal C Kernel (Bootstrapping C!)"
    echo "6) Run ALL Demos Simultaneously!"
    echo "q) Quit"
    echo "============================================="
    read -p "Select a demo to run: " choice

    case $choice in
        1)
            echo "Launching MMIO payload..."
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_mmio.bin"'
            ;;
        2)
            echo "Launching 4-Core SMP payload..."
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_smp.bin 0 0 4"'
            ;;
        3)
            echo "Launching Hardware Interrupt payload..."
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_irq.bin"'
            ;;
        4)
            read -p "Enter first number: " arg1
            read -p "Enter second number: " arg2
            echo "Launching Addition payload with injected arguments: $arg1 + $arg2"
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_add.bin '$arg1' '$arg2'"'
            ;;
        5)
            read -p "Enter RAM size for the Virtual Machine in MB (e.g. 16, 256): " ram_size
            echo "Launching C Kernel payload with ${ram_size}MB of RAM..."
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_ckernel.bin 0 0 1 '$ram_size'"'
            ;;
        6)
            echo "Launching EVERYTHING..."
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_mmio.bin"'
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_smp.bin 0 0 4"'
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_irq.bin"'
            osascript -e 'tell app "Terminal" to do script "cd '"$PROJECT_DIR"' && ./hv_client client_ckernel.bin 0 0 1 128"'
            ;;
        q|Q)
            echo "Exiting..."
            break
            ;;
        *)
            echo "Invalid selection. Please try again."
            ;;
    esac
done
