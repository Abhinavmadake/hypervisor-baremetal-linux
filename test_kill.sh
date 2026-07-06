#!/bin/bash
(
    sleep 1
    echo "mmu"
    sleep 1
    echo "load 50 10"
    sleep 2
    echo "debug"
    sleep 1
    echo "kill 1"
    sleep 2
    echo "halt"
    sleep 1
) | ./hv_client client_ckernel.bin 0 0 1 256 > output_kill.log 2>&1
