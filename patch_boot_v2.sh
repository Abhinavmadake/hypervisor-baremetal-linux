awk '
/b handle_irq/ {
    if (!done_irq) {
        print "    b _asm_handle_irq"
        done_irq = 1
        next
    }
}
/handle_irq:/ {
    print "_asm_handle_sync:"
    print "    sub sp, sp, #272"
    print "    stp x0, x1, [sp, #0]"
    print "    stp x2, x3, [sp, #16]"
    print "    stp x4, x5, [sp, #32]"
    print "    stp x6, x7, [sp, #48]"
    print "    stp x8, x9, [sp, #64]"
    print "    stp x10, x11, [sp, #80]"
    print "    stp x12, x13, [sp, #96]"
    print "    stp x14, x15, [sp, #112]"
    print "    stp x16, x17, [sp, #128]"
    print "    stp x18, x19, [sp, #144]"
    print "    stp x20, x21, [sp, #160]"
    print "    stp x22, x23, [sp, #176]"
    print "    stp x24, x25, [sp, #192]"
    print "    stp x26, x27, [sp, #208]"
    print "    stp x28, x29, [sp, #224]"
    print "    mrs x0, elr_el1"
    print "    mrs x1, spsr_el1"
    print "    stp x0, x1, [sp, #240]"
    print "    str x30, [sp, #256]"
    print ""
    print "    // Check if ESR_EL1 indicates SVC in EL1 (0x15000000)"
    print "    mrs x0, esr_el1"
    print "    lsr x0, x0, #26"
    print "    cmp x0, #0x15"
    print "    b.ne 1f"
    print "    // Advance ELR_EL1 by 4 to skip SVC instruction"
    print "    mrs x0, elr_el1"
    print "    add x0, x0, #4"
    print "    msr elr_el1, x0"
    print "    // Also update saved ELR_EL1"
    print "    str x0, [sp, #240]"
    print "1:"
    print "    mov x0, sp"
    print "    bl _handle_sync"
    print "    mov sp, x0"
    print ""
    print "    ldp x0, x1, [sp, #240]"
    print "    msr elr_el1, x0"
    print "    msr spsr_el1, x1"
    print "    ldp x0, x1, [sp, #0]"
    print "    ldp x2, x3, [sp, #16]"
    print "    ldp x4, x5, [sp, #32]"
    print "    ldp x6, x7, [sp, #48]"
    print "    ldp x8, x9, [sp, #64]"
    print "    ldp x10, x11, [sp, #80]"
    print "    ldp x12, x13, [sp, #96]"
    print "    ldp x14, x15, [sp, #112]"
    print "    ldp x16, x17, [sp, #128]"
    print "    ldp x18, x19, [sp, #144]"
    print "    ldp x20, x21, [sp, #160]"
    print "    ldp x22, x23, [sp, #176]"
    print "    ldp x24, x25, [sp, #192]"
    print "    ldp x26, x27, [sp, #208]"
    print "    ldp x28, x29, [sp, #224]"
    print "    ldr x30, [sp, #256]"
    print "    add sp, sp, #272"
    print "    eret"
    print ""
    print "_asm_handle_irq:"
    next
}
/bl _schedule/ {
    print "    bl _handle_timer"
    next
}
{ print }
' boot.s > boot.s.new && mv boot.s.new boot.s
