import socket
import struct
import sys
import time

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect("/tmp/hv_daemon.sock")

# Send 296 bytes (with 256MB ram size)
payload_path = b"/Users/abhinavmadake/hv_project/client_ckernel.bin"
payload_path += b'\0' * (256 - len(payload_path))
arg0 = 0
arg1 = 0
ram_mb = 256
num_cores = 1
client_id = 0
fd = 0
req = struct.pack("256sQQQiii", payload_path, arg0, arg1, ram_mb, num_cores, client_id, fd)
# That's 256+8+8+8+4+4+4 = 292. Add 4 bytes padding to make it 296
req += b'\0\0\0\0'
s.sendall(req)

s.setblocking(False)
print("Waiting for response...")
for i in range(20):
    time.sleep(0.1)
    try:
        data = s.recv(1024)
        if data:
            print("Received:", data)
    except BlockingIOError:
        pass
s.close()
