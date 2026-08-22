#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pthread.h>
#include <termios.h>
#include <signal.h>

// Wire protocol shared with hv_daemon.c: exactly 784 bytes, no padding.
typedef struct {
    char kernel_path[256];
    char initrd_path[256];
    char cmdline[256];
    uint64_t ram_mb;
    uint64_t num_cores;
} wire_req_t;
_Static_assert(sizeof(wire_req_t) == 784, "wire protocol size drifted");

#define DEFAULT_CMDLINE "console=ttyAMA0 earlycon"

int sock_fd;
struct termios oldt;

void restore_term(int sig) {
    tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
    printf("\n[Client] Terminated.\n");
    exit(0);
}

// Background thread to read physical keystrokes and pipe them into the VM!
void* read_stdin(void* arg) {
    char c;
    while (read(STDIN_FILENO, &c, 1) > 0) {
        if (c == 0x1d) {                 // Ctrl-]: detach console, stop the VM
            restore_term(0);
        }
        write(sock_fd, &c, 1);
    }
    return NULL;
}

static void usage(const char *argv0) {
    printf("Usage:\n");
    printf("  %s <Image> [initrd|-] [num_cores] [ram_mb] [cmdline...]\n", argv0);
    printf("\nDefaults: 1 core, 512 MB RAM, cmdline \"%s\".\n", DEFAULT_CMDLINE);
    printf("Extra args after ram_mb replace the kernel command line.\n");
    printf("Inside the console, press Ctrl-] to detach and shut the VM down.\n");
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

    if (resolve_into(argv[1], req.kernel_path, sizeof(req.kernel_path)) != 0) return 1;

    if (argc > 2 && strcmp(argv[2], "-") != 0) {
        if (resolve_into(argv[2], req.initrd_path, sizeof(req.initrd_path)) != 0) return 1;
    }
    req.num_cores = (argc > 3) ? strtoull(argv[3], NULL, 0) : 1;
    req.ram_mb = (argc > 4) ? strtoull(argv[4], NULL, 0) : 512;

    if (argc > 5) {
        for (int i = 5; i < argc; i++) {
            if (i > 5) strlcat(req.cmdline, " ", sizeof(req.cmdline));
            strlcat(req.cmdline, argv[i], sizeof(req.cmdline));
        }
    } else {
        strlcpy(req.cmdline, DEFAULT_CMDLINE, sizeof(req.cmdline));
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

    // Transmit request to daemon: exactly the 784 wire bytes.
    write(sock_fd, &req, sizeof(req));

    // --- ENABLE RAW TERMINAL MODE FOR TWO-WAY OS COMMUNICATION ---
    tcgetattr(STDIN_FILENO, &oldt);
    struct termios newt = oldt;
    newt.c_lflag &= ~(ICANON | ECHO); // Disable buffering and echoing
    // Give the guest the whole terminal: Ctrl-C/Ctrl-Z/Ctrl-S go to
    // Linux; Ctrl-] is the local escape hatch.
    newt.c_lflag &= ~(ISIG | IEXTEN);
    newt.c_iflag &= ~(IXON | IXOFF);
    printf("[Client] Console attached. Escape with Ctrl-].\n");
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
