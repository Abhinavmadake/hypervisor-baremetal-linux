unsigned long long schedule(unsigned long long current_sp) {
    task_sps[current_task] = current_sp;
    
    int next_task = (current_task + 1) % MAX_TASKS;
    int checked = 0;
    while (checked < MAX_TASKS) {
        if (task_active[next_task] && task_sleep_ticks[next_task] == 0) {
            break;
        }
        next_task = (next_task + 1) % MAX_TASKS;
        checked++;
    }
    
    if (checked == MAX_TASKS) {
        // No tasks ready, wait for interrupt
        __asm__ volatile("wfi");
        // After WFI (timer tick), return to current task to re-evaluate
        return task_sps[current_task];
    }
    
    current_task = next_task;
    unsigned long long ret_sp = task_sps[current_task];
    if (ret_sp > 0x80000000 && ret_sp < 0x90000000 && (ret_sp % 16) == 0) {
        // Valid SP, silent
    } else {
        uart_puts("WTF SP: ");
        uart_puthex(ret_sp);
        uart_puts("\r\n");
    }
    return ret_sp;
}
