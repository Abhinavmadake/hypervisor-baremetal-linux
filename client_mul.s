.global _start
.align 2
_start:
    // We expect the hypervisor host to inject our starting values 
    // directly into registers x0 and x1 before starting this vCPU!
    mul x0, x0, x1
    
1:  hvc #0              // Trap back to the host
    add x0, x0, #10     // Host resumes us here, we increment by 10 this time
    b 1b                // Loop back
