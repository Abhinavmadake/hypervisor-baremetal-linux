#!/bin/bash
make clean && make || exit 1
(
    sleep 1
    echo "run A"
    sleep 1
    echo "run B"
    sleep 3
    echo "halt"
    sleep 1
) | ./hv_client client_ckernel.bin 0 0 1 256 > output3.log 2>&1

cat output3.log
