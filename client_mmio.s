.global _start
.align 2
_start:
    // Virtual UART MMIO address mapped by our hypervisor
    mov x1, #0x90000000
    
    // Load the physical address of our string into x2
    adr x2, string_data
    
print_loop:
    // Load 1 byte from the string, and increment the x2 pointer
    ldrb w0, [x2], #1    
    
    // If the byte is 0 (null terminator), we are done!
    cbz w0, done         
    
    // Write the byte to the UART MMIO address!
    // This memory address isn't backed by RAM, so the Apple Silicon 
    // immediately triggers a hardware Data Abort trap to the hypervisor!
    strb w0, [x1]        
    
    // Loop around to print the next character
    b print_loop
    
done:
    // Tell the hypervisor we want to gracefully shutdown by passing immediate 1
    hvc #1               

string_data:
    .asciz "Hello from the Virtual Machine via MMIO!\n"
    .align 2
