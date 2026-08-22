CC = clang
CFLAGS = -Wall -framework Hypervisor
ENTITLEMENTS = entitlements.plist

all: hv_daemon hv_client sign

hv_daemon: hv_daemon.c linux_guest.c fdt.c linux_guest.h fdt.h
	$(CC) $(CFLAGS) -o hv_daemon hv_daemon.c linux_guest.c fdt.c

hv_client: hv_client.c
	$(CC) -Wall -o hv_client hv_client.c

sign: hv_daemon $(ENTITLEMENTS)
	codesign -s - --entitlements $(ENTITLEMENTS) --force hv_daemon

clean:
	rm -f hv_daemon hv_client
