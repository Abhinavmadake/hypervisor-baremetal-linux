import socket
import struct
import time

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect("/tmp/hv_daemon.sock")

payload_path = b"/Users/abhinavmadake/hv_project/client_ckernel.bin"
arg0 = 2048
arg1 = 0
num_cores = 1
ram_mb = 256

req = struct.pack("!256sQQII", payload_path, arg0, arg1, num_cores, ram_mb)
s.sendall(req + b'\0' * 4)

def wait_for_prompt():
    buf = b""
    while b"root@hv-guest:~# " not in buf:
        data = s.recv(1024)
        if not data: break
        buf += data
    return buf

print(wait_for_prompt().decode('utf-8'))

# Send the command
print("Sending 'multitask'...")
s.sendall(b"multitask\r")

# Read output for 5 seconds
start = time.time()
while time.time() - start < 5:
    s.settimeout(1.0)
    try:
        data = s.recv(4096)
        if data:
            print(data.decode('utf-8'), end='', flush=True)
    except socket.timeout:
        pass
    except Exception as e:
        print("Error:", e)
        break

print("\nDone testing multitasking.")
s.close()
