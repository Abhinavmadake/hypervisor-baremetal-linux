char uart_getc() {
    volatile unsigned int *uart_data = (volatile unsigned int *)0x100000000ULL;
    while (!(uart_data[6] & 0x10)) { // Wait for RX FIFO not empty
        __asm__ volatile("wfi");
    }
    return uart_data[0];
}
