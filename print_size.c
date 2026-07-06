#include <stdio.h>
#include <stdint.h>
typedef struct {
    char payload_path[256];
    uint64_t arg0;
    uint64_t arg1;
    uint32_t num_cores;
    uint32_t ram_mb;
} hv_client_req_t;
int main() { printf("Size: %lu\n", sizeof(hv_client_req_t)); return 0; }
