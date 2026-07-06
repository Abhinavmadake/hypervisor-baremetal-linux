.global _start
.align 2
_start:
    // x0 contains our Core ID (injected by the Hypervisor during vCPU init!)
    mov x1, #0x90000000 // UART MMIO
    
    // Check if we are Core 0 (The Boot Processor)
    cbz x0, core0
    
    // We are a secondary core!
    adr x2, str_secondary
    b print_loop
    
core0:
    // We are the primary boot core!
    adr x2, str_primary
    
print_loop:
    ldrb w3, [x2], #1
    cbz w3, done
    strb w3, [x1]        // Write to UART -> Traps to Hypervisor
    
    // Add a busy-wait delay so the parallelism is visible to the human eye!
    mov x4, #0x50000
delay:
    subs x4, x4, #1
    b.ne delay
    
    b print_loop

done:
    hvc #1               // Graceful exit

str_primary:
    .asciz "Core 0 (Boot Processor) initialized!\n"
    .align 2
str_secondary:
    .asciz "Secondary Core online.\n"
    .align 2
