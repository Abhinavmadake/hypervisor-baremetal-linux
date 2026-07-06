.global _start
.align 2
_start:
    // Basic math problem
    mov x0, #5
    mov x1, #7
    add x0, x0, x1
    
    // Hypervisor trap loop
1:  hvc #0              // Trap out to the hypervisor
    add x0, x0, #1      // The hypervisor will advance the PC here, so we add 1 to x0
    b 1b                // Loop back to the hvc trap
