void idle_task_func() {
    while (1) {
        __asm__ volatile("wfi");
    }
}
