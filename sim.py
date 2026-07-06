def hex_str(v): return hex(v)

sp = 0x90000000
sp -= 0xf0
print(f"kmain sp: {hex_str(sp)}")
cmd = sp + 0x4c
print(f"cmd: {hex_str(cmd)}")

sp -= 0x30
print(f"gets sp: {hex_str(sp)}")

sp -= 0x20
print(f"uart_getc sp: {hex_str(sp)}")

# yield
# svc 0 traps to _asm_handle_sync
sp -= 0x110
print(f"_asm_handle_sync sp: {hex_str(sp)}")
current_sp = sp

# schedule called
task_sps_0 = current_sp

print(f"task_sps[0] = {hex_str(task_sps_0)}")
