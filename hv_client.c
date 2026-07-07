#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pthread.h>
#include <termios.h>
#include <signal.h>

// Wire protocol shared with hv_daemon.c: exactly 800 bytes, no padding.
#define BOOT_MODE_FLAT  0
#define BOOT_MODE_LINUX 1

typedef struct {
    char payload_path[256];
    char initrd_path[256];
    char cmdline[256];
    uint64_t arg0;
    uint64_t arg1;
    uint64_t ram_mb;
    uint32_t num_cores;
    uint32_t boot_mode;
} wire_req_t;
_Static_assert(sizeof(wire_req_t) == 800, "wire protocol size drifted");

#define DEFAULT_LINUX_CMDLINE "console=ttyAMA0 earlycon"

int sock_fd;
struct termios oldt;
int linux_mode = 0;

void restore_term(int sig) {
    tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
    printf("\n[Client] Terminated.\n");
    exit(0);
}

// Background thread to read physical keystrokes and pipe them into the VM!
void* read_stdin(void* arg) {
    char c;
    while (read(STDIN_FILENO, &c, 1) > 0) {
        if (linux_mode && c == 0x1d) {   // Ctrl-]: detach console, stop the VM
            restore_term(0);
        }
        write(sock_fd, &c, 1);
    }
    return NULL;
}

static void usage(const char *argv0) {
    printf("Usage:\n");
    printf("  %s <payload.bin> [arg1] [arg2] [num_cores] [ram_mb]\n", argv0);
    printf("  %s --linux <Image> [initrd|-] [num_cores] [ram_mb] [cmdline...]\n", argv0);
    printf("\nLinux mode defaults: 1 core, 512 MB RAM, cmdline \"%s\".\n", DEFAULT_LINUX_CMDLINE);
    printf("Extra args after ram_mb replace the kernel command line.\n");
    printf("Inside a Linux console, press Ctrl-] to detach and shut the VM down.\n");
}

static int resolve_into(const char *path, char *dst, size_t cap) {
    char *abs = realpath(path, NULL);
    if (!abs) {
        printf("Invalid path: %s\n", path);
        return -1;
    }
    strncpy(dst, abs, cap - 1);
    free(abs);
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    wire_req_t req;
    memset(&req, 0, sizeof(req));

    if (strcmp(argv[1], "--linux") == 0) {
        if (argc < 3) {
            usage(argv[0]);
            return 1;
        }
        linux_mode = 1;
        req.boot_mode = BOOT_MODE_LINUX;
        if (resolve_into(argv[2], req.payload_path, sizeof(req.payload_path)) != 0) return 1;

        if (argc > 3 && strcmp(argv[3], "-") != 0) {
            if (resolve_into(argv[3], req.initrd_path, sizeof(req.initrd_path)) != 0) return 1;
        }
        req.num_cores = (argc > 4) ? (uint32_t)atoi(argv[4]) : 1;
        req.ram_mb = (argc > 5) ? strtoull(argv[5], NULL, 0) : 512;

        if (argc > 6) {
            for (int i = 6; i < argc; i++) {
                if (i > 6) strlcat(req.cmdline, " ", sizeof(req.cmdline));
                strlcat(req.cmdline, argv[i], sizeof(req.cmdline));
            }
        } else {
            strlcpy(req.cmdline, DEFAULT_LINUX_CMDLINE, sizeof(req.cmdline));
        }
    } else {
        req.boot_mode = BOOT_MODE_FLAT;
        if (resolve_into(argv[1], req.payload_path, sizeof(req.payload_path)) != 0) return 1;

        if (argc > 2) req.arg0 = strtoull(argv[2], NULL, 0);
        if (argc > 3) req.arg1 = strtoull(argv[3], NULL, 0);
        if (argc > 4) req.num_cores = (uint32_t)atoi(argv[4]);
        else req.num_cores = 1;

        if (argc > 5) req.ram_mb = strtoull(argv[5], NULL, 0);
        else req.ram_mb = 1;
    }

    sock_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/tmp/hv_daemon.sock", sizeof(addr.sun_path)-1);

    if (connect(sock_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        printf("Failed to connect to Hypervisor Daemon. Is it running?\n");
        return 1;
    }

    // Transmit request to daemon: exactly the 800 wire bytes.
    write(sock_fd, &req, sizeof(req));

    // --- ENABLE RAW TERMINAL MODE FOR TWO-WAY OS COMMUNICATION ---
    tcgetattr(STDIN_FILENO, &oldt);
    struct termios newt = oldt;
    newt.c_lflag &= ~(ICANON | ECHO); // Disable buffering and echoing
    if (linux_mode) {
        // Give the guest the whole terminal: Ctrl-C/Ctrl-Z/Ctrl-S go to
        // Linux; Ctrl-] is the local escape hatch.
        newt.c_lflag &= ~(ISIG | IEXTEN);
        newt.c_iflag &= ~(IXON | IXOFF);
        printf("[Client] Console attached. Escape with Ctrl-].\n");
    }
    tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    signal(SIGINT, restore_term);

    pthread_t tid;
    pthread_create(&tid, NULL, read_stdin, NULL);

    // Read response stream from hypervisor
    char buf[1024];
    int n;
    while ((n = read(sock_fd, buf, sizeof(buf))) > 0) {
        int written = 0;
        while (written < n) {
            int ret = write(STDOUT_FILENO, buf + written, n - written);
            if (ret <= 0) break;
            written += ret;
        }
    }

    restore_term(0);
    return 0;
}
