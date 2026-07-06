.global _start

_start:
    b setup

// The Exception Vector Table MUST be strictly aligned to a 2KB boundary (0x800)
.align 11
vector_table:
    // --- Current EL with SP0 (Exceptions while using SP_EL0) ---
    .align 7; b unhandled // Synchronous
    .align 7; b unhandled // IRQ
    .align 7; b unhandled // FIQ
    .align 7; b unhandled // SError

    // --- Current EL with SPx (Exceptions while using SP_EL1) ---
    // This is where hardware interrupts directed at the Kernel will land!
    .align 7; b unhandled // Synchronous
    .align 7; b handle_irq // IRQ
    .align 7; b unhandled // FIQ
    .align 7; b unhandled // SError

    // --- Lower EL running AArch64 ---
    .align 7; b unhandled
    .align 7; b unhandled
    .align 7; b unhandled
    .align 7; b unhandled

    // --- Lower EL running AArch32 ---
    .align 7; b unhandled
    .align 7; b unhandled
    .align 7; b unhandled
    .align 7; b unhandled

unhandled:
    hvc #2 // Tell hypervisor we crashed

handle_irq:
    // 1. PRESERVE CPU STATE (Context Save)
    stp x0, x1, [sp, #-16]!
    stp x2, x3, [sp, #-16]!
    stp x4, x30, [sp, #-16]!

    // 2. Acknowledge to Hypervisor (so it stops asserting the physical pin)
    hvc #3

    // 3. HANDLE THE INTERRUPT (Print string via MMIO)
    mov x1, #0x100000000
    adr x2, str_irq
print_irq:
    ldrb w3, [x2], #1
    cbz w3, irq_done
    strb w3, [x1]
    b print_irq

irq_done:
    // 4. RESTORE CPU STATE (Context Restore)
    ldp x4, x30, [sp], #16
    ldp x2, x3, [sp], #16
    ldp x0, x1, [sp], #16

    // 5. RESUME INTERRUPTED PROGRAM
    eret

setup:
    // Tell the CPU hardware where our Exception Vector Table is located
    adr x0, vector_table
    msr vbar_el1, x0

    // Unmask hardware interrupts in the DAIF register.
    // 'I' bit is bit 7 (value 2 in daifclr immediate context)
    msr daifclr, #2 
    
    mov x1, #0x100000000
    
main_loop:
    mov w3, #'.'
    strb w3, [x1]
    
    // Arbitrary delay so it doesn't print instantly
    mov x4, #0x500000
delay:
    subs x4, x4, #1
    b.ne delay

    b main_loop

str_irq:
    .asciz "\n\n   >>> [GUEST-KERNEL] HARDWARE INTERRUPT RECEIVED! Simulating context switch... <<<\n\n"
    .align 2
