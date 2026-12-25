# Builds the host-side mock: the USB/IP code with a fake device behind it, so
# the protocol can be tested against the real `usbip` tools without an ESP32.
#
#   make            # builds ./mock_device and the test binaries
#   make check      # runs the wire-format tests
#   make e2e        # server session: import, descriptors, bulk round-trip
#   make e2e-dongle # client module, the one the Mac dongle will use
#   ./mock_device & usbip list -r 127.0.0.1

CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -pthread
CPPFLAGS += -I../../components/usbip

PROTO := ../../components/usbip/usbip_proto.c ../../components/usbip/session.c ../../components/usbip/client.c ../../components/usbip/descriptors.c ../../components/usbip/mirror.c
HEADERS := ../../components/usbip/usbip_proto.h ../../components/usbip/session.h ../../components/usbip/client.h ../../components/usbip/io.h ../../components/usbip/descriptors.h ../../components/usbip/mirror.h

all: mock_device test_proto test_client test_dongle test_mirror test_iso

mock_device: $(PROTO) mock_device.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(PROTO) mock_device.c

test_proto: test_proto.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ ../../components/usbip/usbip_proto.c ../../components/usbip/descriptors.c test_proto.c

test_client: $(PROTO) test_client.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(PROTO) test_client.c

test_dongle: $(PROTO) test_dongle.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(PROTO) test_dongle.c

test_mirror: $(PROTO) test_mirror.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(PROTO) test_mirror.c

test_iso: ../../components/usbip/usbip_proto.c ../../components/usbip/client.c test_iso.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ ../../components/usbip/usbip_proto.c ../../components/usbip/client.c test_iso.c

check: test_proto test_iso
	./test_proto
	./test_iso

# Runs the mock and drives a full import and bulk round-trip against it.
e2e: mock_device test_client
	./mock_device 3241 usb & \
	pid=$$!; sleep 0.3; \
	kill -0 $$pid 2>/dev/null || { echo "mock failed to start (port busy?)"; exit 1; }; \
	./test_client 3241; \
	rc=$$?; kill $$pid; exit $$rc

# The same, through the client module the dongle firmware will use.
e2e-dongle: mock_device test_dongle
	./mock_device 3243 usb & \
	pid=$$!; sleep 0.3; \
	kill -0 $$pid 2>/dev/null || { echo "mock failed to start (port busy?)"; exit 1; }; \
	./test_dongle 3243; \
	rc=$$?; kill $$pid; exit $$rc

# The mirror a gadget drives: submit, completion, stall, unlink.
e2e-mirror: mock_device test_mirror
	./mock_device 3244 usb & \
	pid=$$!; sleep 0.3; \
	kill -0 $$pid 2>/dev/null || { echo "mock failed to start (port busy?)"; exit 1; }; \
	./test_mirror 3244; \
	rc=$$?; kill $$pid; exit $$rc

# An unplugged board: empty device list, refused import.
e2e-absent: mock_device test_client test_dongle
	./mock_device 3242 usb absent & \
	pid=$$!; sleep 0.3; \
	kill -0 $$pid 2>/dev/null || { echo "mock failed to start (port busy?)"; exit 1; }; \
	./test_client 3242 absent && ./test_client 3242 list 0 && ./test_dongle 3242 absent; \
	rc=$$?; kill $$pid; exit $$rc

# Everything, with the sanitizers on.
e2e-asan: clean
	$(MAKE) CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" e2e e2e-dongle e2e-mirror e2e-absent

clean:
	rm -f mock_device test_proto test_client test_dongle test_mirror test_iso

.PHONY: all check e2e e2e-dongle e2e-mirror e2e-absent e2e-asan clean
