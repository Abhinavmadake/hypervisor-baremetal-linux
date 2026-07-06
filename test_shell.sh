#!/bin/bash
make clean && make || exit 1
(
    sleep 1
    echo "run A"
    sleep 1
    echo "run B"
    sleep 1
    echo "tasks"
    sleep 1
    echo "kill 1"
    sleep 1
    echo "tasks"
    sleep 1
    echo "halt"
    sleep 1
) | ./hv_client client_ckernel.bin 0 0 1 256 > output2.log 2>&1

cat output2.log
