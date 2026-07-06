#!/bin/bash
make clean && make || exit 1
(
    sleep 1
    echo "mmu"
    sleep 1
    echo "halt"
    sleep 1
) | ./hv_client client_ckernel.bin 0 0 1 256 > output_mmu.log 2>&1

cat output_mmu.log
