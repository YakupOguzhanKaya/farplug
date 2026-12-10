# Builds the host-side mock: the USB/IP session code with a fake device behind
# it, so the protocol can be tested against the real `usbip` client without an
# ESP32.
#
#   make            # builds ./mock_device
#   make check      # runs the wire-format tests
#   ./mock_device & usbip list -r 127.0.0.1

CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter
CPPFLAGS += -I../main

SRC := ../main/usbip_proto.c ../main/session.c mock_device.c

all: mock_device

mock_device: $(SRC) ../main/usbip_proto.h ../main/session.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SRC)

test_proto: test_proto.c ../main/usbip_proto.c ../main/usbip_proto.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_proto.c ../main/usbip_proto.c

test_client: test_client.c ../main/usbip_proto.c ../main/usbip_proto.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ test_client.c ../main/usbip_proto.c

check: test_proto
	./test_proto

# Runs the mock and drives a full import and bulk round-trip against it.
e2e: mock_device test_client
	./mock_device 3241 usb & \
	pid=$$!; sleep 0.3; \
	./test_client 3241; \
	rc=$$?; kill $$pid; exit $$rc

# An unplugged board: empty device list, refused import.
e2e-absent: mock_device test_client
	./mock_device 3242 usb absent & \
	pid=$$!; sleep 0.3; \
	./test_client 3242 absent && ./test_client 3242 list 0; \
	rc=$$?; kill $$pid; exit $$rc

# Everything, with the sanitizers on.
e2e-asan: clean
	$(MAKE) CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" e2e e2e-absent

clean:
	rm -f mock_device test_proto test_client

.PHONY: all check e2e e2e-absent e2e-asan clean
