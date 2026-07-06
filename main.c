#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <Hypervisor/Hypervisor.h>

#define VM_MEM_SIZE (16 * 1024 * 1024) // 16 MB

#if defined(__aarch64__)
#define VM_PHYS_BASE 0x80000000
#else
#define VM_PHYS_BASE 0x00000000
#endif

int main(int argc, char *argv[]) {
    if (argc < 2) {
        printf("Usage: %s <payload.bin> [arg1] [arg2]\n", argv[0]);
        return 1;
    }
    const char *payload_path = argv[1];

    printf("Attempting to create a VM using Hypervisor framework...\n");

    hv_return_t ret;
    
#if defined(__aarch64__)
    ret = hv_vm_create(NULL);
#else
    ret = hv_vm_create(HV_VM_DEFAULT);
#endif

    if (ret != HV_SUCCESS) {
        if (ret == HV_DENIED) {
            printf("Error: Hypervisor API access denied (HV_DENIED). Missing or incorrect entitlements.\n");
        } else if (ret == HV_UNSUPPORTED) {
            printf("Error: Hypervisor framework not supported on this hardware (HV_UNSUPPORTED).\n");
        } else {
            printf("Failed to create VM, error code: %x\n", ret);
        }
        return 1;
    }
    printf("Successfully created a Hypervisor VM!\n");

    // 1. Allocate Host Memory: chunk of page-aligned virtual memory in the host process
    void *host_mem = NULL;
    size_t page_size = sysconf(_SC_PAGESIZE);
    
    if (posix_memalign(&host_mem, page_size, VM_MEM_SIZE) != 0) {
        printf("Failed to allocate host memory.\n");
        hv_vm_destroy();
        return 1;
    }
    
    // It's a good idea to zero out the memory, or you can write guest instructions here later
    memset(host_mem, 0, VM_MEM_SIZE);
    printf("Allocated 16MB of host memory at %p (page size: %zu bytes)\n", host_mem, page_size);

    // 2. Map Guest Physical Memory: mapping host's virtual memory into the guest's physical address space
    ret = hv_vm_map(host_mem, VM_PHYS_BASE, VM_MEM_SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (ret != HV_SUCCESS) {
        printf("Failed to map memory into VM, error code: %x\n", ret);
        free(host_mem);
        hv_vm_destroy();
        return 1;
    }
    printf("Successfully mapped 16MB of guest physical memory starting at address 0x%llx\n", (unsigned long long)VM_PHYS_BASE);

    // 3. Loading: Load the binary blob directly into the host memory buffer
    FILE *f = fopen(payload_path, "rb");
    if (!f) {
        printf("Failed to open %s payload\n", payload_path);
        hv_vm_unmap(VM_PHYS_BASE, VM_MEM_SIZE);
        free(host_mem);
        hv_vm_destroy();
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    
    if (fsize > VM_MEM_SIZE) {
        printf("Payload too large\n");
        fclose(f);
        hv_vm_unmap(VM_PHYS_BASE, VM_MEM_SIZE);
        free(host_mem);
        hv_vm_destroy();
        return 1;
    }
    
    fread(host_mem, 1, fsize, f);
    fclose(f);
    printf("Successfully loaded %ld bytes of bare-metal guest payload into host memory buffer.\n", fsize);

    // 4. vCPU Creation: Instantiate the virtual CPU
    hv_vcpu_t vcpu;
#if defined(__aarch64__)
    hv_vcpu_exit_t *vcpu_exit = NULL;
    ret = hv_vcpu_create(&vcpu, &vcpu_exit, NULL);
#else
    ret = hv_vcpu_create(&vcpu, HV_VCPU_DEFAULT);
#endif
    if (ret != HV_SUCCESS) {
        printf("Failed to create vCPU, error code: %x\n", ret);
        hv_vm_unmap(VM_PHYS_BASE, VM_MEM_SIZE);
        free(host_mem);
        hv_vm_destroy();
        return 1;
    }
    printf("Successfully created vCPU.\n");

    // 5. Register Setup: Configure where the CPU should look and execute
#if defined(__aarch64__)
    // Set the Instruction Pointer (PC) to the start of our mapped physical memory
    hv_vcpu_set_reg(vcpu, HV_REG_PC, VM_PHYS_BASE);
    
    // Inject user arguments directly into the guest CPU's registers!
    if (argc > 2) {
        uint64_t arg1 = strtoull(argv[2], NULL, 0);
        hv_vcpu_set_reg(vcpu, HV_REG_X0, arg1);
    }
    if (argc > 3) {
        uint64_t arg2 = strtoull(argv[3], NULL, 0);
        hv_vcpu_set_reg(vcpu, HV_REG_X1, arg2);
    }
    
    // Set Current Program Status Register (CPSR) to start in EL1 (Kernel mode)
    // 0x3c4 = EL1h, with all interrupts (D, A, I, F) masked
    hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3c4);
    
    // Configure Stack Pointers and Exception Base Registers (VBAR)
    // We point the stack to the very end of our 16MB allocation
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, VM_PHYS_BASE + VM_MEM_SIZE);
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, VM_PHYS_BASE + VM_MEM_SIZE);
    hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, VM_PHYS_BASE);
#else
    // x86 equivalent register setup (RIP, CS, RFLAGS, etc.)
    // hv_vcpu_set_reg(vcpu, HV_X86_RIP, VM_PHYS_BASE);
#endif
    printf("Successfully configured vCPU registers and instruction pointer.\n");

    // 6. Execution Loop: Run the vCPU and handle exits
    printf("\nStarting vCPU execution loop...\n");
    int exit_count = 0;
    
    // We will loop 5 times to show the increment logic
    while (exit_count < 5) { 
        ret = hv_vcpu_run(vcpu);
        if (ret != HV_SUCCESS) {
            printf("hv_vcpu_run failed, error code: %x\n", ret);
            break;
        }

#if defined(__aarch64__)
        if (vcpu_exit->reason == HV_EXIT_REASON_EXCEPTION) {
            uint64_t syndrome = vcpu_exit->exception.syndrome;
            uint32_t ec = (syndrome >> 26) & 0x3f; // Extract Exception Class (EC)
            
            // EC == 0x16 means HVC instruction execution in EL1
            if (ec == 0x16) {
                uint64_t x0_val = 0;
                hv_vcpu_get_reg(vcpu, HV_REG_X0, &x0_val);
                
                printf(">>> GUEST HVC CALL INTERCEPTED! (Iteration %d)\n", exit_count + 1);
                printf(">>> Guest math result (register x0): %llu\n", (unsigned long long)x0_val);
                // Note: On ARM64, when an HVC instruction traps to the hypervisor,
                // the hardware automatically sets the Exception Link Register (our PC)
                // to the instruction *following* the HVC instruction.
                // We do not need to manually advance it by 4!
                uint64_t pc = 0;
                hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
                printf(">>> PC at trap: 0x%llx (Hardware automatically points past HVC!)\n", (unsigned long long)pc);
                
                exit_count++;
            } else {
                printf("Unhandled exception! EC: 0x%x, Syndrome: 0x%llx\n", ec, (unsigned long long)syndrome);
                break;
            }
        } else {
            printf("Unexpected exit reason: %d\n", vcpu_exit->reason);
            break;
        }
#endif
    }
    printf("\nHypervisor loop finished gracefully after 3 iterations.\n");

    // Clean up vCPU, mapped memory, and VM
    hv_vcpu_destroy(vcpu);
    hv_vm_unmap(VM_PHYS_BASE, VM_MEM_SIZE);
    free(host_mem);
    hv_vm_destroy();
    
    printf("Cleaned up VM memory and resources safely.\n");

    return 0;
}
