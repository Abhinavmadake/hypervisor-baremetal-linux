#!/bin/bash
make clean && make || exit 1
(
    sleep 1
    echo "mmu"
    sleep 1
    echo "load 50 10"
    sleep 3
    echo "tasks"
    sleep 1
    echo "halt"
    sleep 1
) | ./hv_client client_ckernel.bin 0 0 1 256 > output_load.log 2>&1

cat output_load.log
