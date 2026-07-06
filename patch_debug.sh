sed -i '' -e '/else if (strcmp(cmd, msg_mmu) == 0)/i\
        else if (strcmp(cmd, "debug") == 0) {\
            for(int i=0; i<4; i++) {\
                uart_puts("Task ");\
                uart_put_num(i);\
                uart_puts(" SP: 0x");\
                uart_puthex(task_sps[i]);\
                uart_puts("\\r\\n");\
            }\
        }' kernel.c
