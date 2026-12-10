/* Drives one import and a few URBs against the mock server, so the data phase
 * is exercised without root and without vhci_hcd.
 *
 * It does the import, then GET_DESCRIPTOR, a bulk OUT and a bulk IN. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "usbip_proto.h"

static int failures;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static int read_full(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static uint32_t seq;

/* Sends a CMD_SUBMIT and returns the reply. `data` is the OUT payload on the
 * way out and the IN payload on the way back. */
static size_t submit(int fd, uint32_t ep, uint32_t direction, const uint8_t setup[8],
                     uint8_t *data, size_t len, int32_t *status) {
    uint8_t hdr[USBIP_CMD_HEADER_LEN] = {0};
    uint32_t s = ++seq;
    usbip_put_u32(hdr, CMD_SUBMIT);
    usbip_put_u32(hdr + 4, s);
    usbip_put_u32(hdr + 8, 0x00010002);
    usbip_put_u32(hdr + 12, direction);
    usbip_put_u32(hdr + 16, ep);
    if (direction == USBIP_DIR_IN) {
        usbip_put_u32(hdr + 20, USBIP_URB_DIR_IN);
    }
    usbip_put_u32(hdr + 24, (uint32_t)len);
    if (setup != NULL) {
        memcpy(hdr + 40, setup, 8);
    }
    write_full(fd, hdr, sizeof(hdr));
    if (direction == USBIP_DIR_OUT && len > 0) {
        write_full(fd, data, len);
    }

    read_full(fd, hdr, sizeof(hdr));
    CHECK(usbip_get_u32(hdr) == RET_SUBMIT);
    CHECK(usbip_get_u32(hdr + 4) == s);
    *status = (int32_t)usbip_get_u32(hdr + 20);
    size_t actual = usbip_get_u32(hdr + 24);
    if (direction == USBIP_DIR_IN && actual > 0) {
        if (actual > len) {
            return (size_t)-1;
        }
        read_full(fd, data, actual);
    }
    return actual;
}

int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : USBIP_DEFAULT_PORT;
    bool expect_absent = argc > 2 && strcmp(argv[2], "absent") == 0;
    bool list_mode = argc > 2 && strcmp(argv[2], "list") == 0;
    int expect_count = argc > 3 ? atoi(argv[3]) : 1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        return 1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    /* Import. */
    uint8_t req[USBIP_OP_HEADER_LEN + USBIP_BUSID_LEN] = {0};
    if (list_mode) {
        /* Device list only: `usbip list` has no port option, so this is how the
         * empty-port case gets checked against a non-default port. */
        usbip_put_op_header(req, OP_REQ_DEVLIST, 0);
        write_full(fd, req, USBIP_OP_HEADER_LEN);
        uint8_t hdr[USBIP_OP_HEADER_LEN + 4];
        read_full(fd, hdr, sizeof(hdr));
        CHECK(usbip_op_code(hdr) == OP_REP_DEVLIST);
        uint32_t count = usbip_get_u32(hdr + USBIP_OP_HEADER_LEN);
        printf("devices=%u\n", count);
        CHECK((int)count == expect_count);
        close(fd);
        if (failures != 0) {
            fprintf(stderr, "%d check(s) failed\n", failures);
            return 1;
        }
        return 0;
    }

    /* farplug's own info request: the client uses it for labels. */
    uint8_t info[USBIP_OP_HEADER_LEN + 4 + 256];
    memset(req, 0, sizeof(req));
    usbip_put_op_header(req, OP_REQ_INFO, 0);
    write_full(fd, req, USBIP_OP_HEADER_LEN);
    read_full(fd, info, USBIP_OP_HEADER_LEN + 4);
    CHECK(usbip_op_code(info) == OP_REP_INFO);
    uint32_t info_len = usbip_get_u32(info + USBIP_OP_HEADER_LEN);
    CHECK(info_len > 0 && info_len < sizeof(info) - USBIP_OP_HEADER_LEN - 4);
    read_full(fd, info + USBIP_OP_HEADER_LEN + 4, info_len);
    info[USBIP_OP_HEADER_LEN + 4 + info_len] = 0;
    if (expect_absent) {
        CHECK(strstr((char *)info + USBIP_OP_HEADER_LEN + 4, "\"devices\":[]") != NULL);
    } else {
        CHECK(strstr((char *)info + USBIP_OP_HEADER_LEN + 4, "\"id\":\"usb\"") != NULL);
    }

    usbip_put_op_header(req, OP_REQ_IMPORT, 0);
    memcpy(req + USBIP_OP_HEADER_LEN, "usb", 3);
    write_full(fd, req, sizeof(req));

    uint8_t reply[USBIP_OP_HEADER_LEN + USBIP_DEVICE_LEN];
    read_full(fd, reply, USBIP_OP_HEADER_LEN);
    CHECK(usbip_op_code(reply) == OP_REP_IMPORT);

    if (expect_absent) {
        /* An unplugged board must refuse the import rather than advertise a
         * device that is not there. */
        CHECK(usbip_op_status(reply) == USBIP_STATUS_NO_DEVICE);
        close(fd);
        if (failures != 0) {
            fprintf(stderr, "%d check(s) failed\n", failures);
            return 1;
        }
        printf("import refused with NO_DEVICE as expected\n");
        return 0;
    }

    CHECK(usbip_op_status(reply) == USBIP_STATUS_OK);
    read_full(fd, reply + USBIP_OP_HEADER_LEN, USBIP_DEVICE_LEN);

    usbip_device_t dev;
    char path[USBIP_PATH_LEN];
    char busid[USBIP_BUSID_LEN];
    usbip_decode_device(reply + USBIP_OP_HEADER_LEN, &dev, path, busid);
    CHECK(strcmp(busid, "usb") == 0);
    CHECK(dev.vendor_id == 0x10c4);
    CHECK(dev.product_id == 0xea60);

    /* GET_DESCRIPTOR(DEVICE): the same request vhci_hcd makes on attach. */
    int32_t status = -1;
    uint8_t desc[18] = {0};
    uint8_t setup[8] = {0x80, 6, 0x00, 0x01, 0, 0, 18, 0};
    size_t n = submit(fd, 0, USBIP_DIR_IN, setup, desc, sizeof(desc), &status);
    CHECK(status == 0);
    CHECK(n == 18);
    CHECK(desc[0] == 18);
    CHECK(desc[1] == 0x01);
    /* USB descriptors are little-endian, unlike the USB/IP headers around
     * them: a device descriptor carries 0xc4 0x10 for vendor id 0x10c4. */
    CHECK((uint16_t)(desc[8] | (desc[9] << 8)) == 0x10c4);
    CHECK((uint16_t)(desc[10] | (desc[11] << 8)) == 0xea60);
    /* Bulk OUT, then bulk IN: the fake device echoes. */
    uint8_t payload[64];
    memcpy(payload, "hello", 5);
    n = submit(fd, 1, USBIP_DIR_OUT, NULL, payload, 5, &status);
    CHECK(status == 0);
    CHECK(n == 5);

    memset(payload, 0, sizeof(payload));
    n = submit(fd, 2, USBIP_DIR_IN, NULL, payload, 5, &status);
    CHECK(status == 0);
    CHECK(n == 5);
    CHECK(memcmp(payload, "hello", 5) == 0);

    /* A stall is reported, not swallowed. */
    uint8_t bad[8] = {0xc0, 0xff, 0, 0, 0, 0, 1, 0};
    n = submit(fd, 0, USBIP_DIR_IN, bad, payload, 1, &status);
    CHECK(status == -32);
    CHECK(n == 0);

    /* Unlink of a seqnum that already finished is acknowledged. */
    uint8_t un[USBIP_CMD_HEADER_LEN] = {0};
    usbip_put_u32(un, CMD_UNLINK);
    usbip_put_u32(un + 4, ++seq);
    usbip_put_u32(un + 20, 1);
    write_full(fd, un, sizeof(un));
    read_full(fd, un, sizeof(un));
    CHECK(usbip_get_u32(un) == RET_UNLINK);
    CHECK(usbip_get_u32(un + 4) == 1);

    close(fd);
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("import, descriptors and bulk round-trip ok\n");
    return 0;
}
