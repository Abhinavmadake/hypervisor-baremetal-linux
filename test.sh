./hv_daemon > daemon.log 2>&1 &
DAEMON_PID=$!
sleep 1
./hv_client client_ckernel.bin arg1 arg2 1 256
