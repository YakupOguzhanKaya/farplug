/* Exercises the client module the dongle firmware will use: list, import and a
 * few URBs, against the same mock server the server-side tests use.
 *
 * usage: test_dongle PORT [absent]
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "client.h"

static int failures;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static int read_full(void *ctx, void *buf, size_t len) {
    int fd = *(int *)ctx;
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

static int write_full(void *ctx, const void *buf, size_t len) {
    int fd = *(int *)ctx;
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

static void control_setup(uint8_t setup[8], uint8_t bm, uint8_t req, uint16_t val,
                          uint16_t len) {
    setup[0] = bm;
    setup[1] = req;
    setup[2] = (uint8_t)(val & 0xff);
    setup[3] = (uint8_t)(val >> 8);
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = (uint8_t)(len & 0xff);
    setup[7] = (uint8_t)(len >> 8);
}

int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : USBIP_DEFAULT_PORT;
    bool expect_absent = argc > 2 && strcmp(argv[2], "absent") == 0;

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

    usbip_io_t io = {.read_full = read_full, .write_full = write_full, .ctx = &fd};

    /* List. */
    usbip_remote_t list[4];
    int count = usbip_client_list(&io, list, 4);
    CHECK(count >= 0);
    if (expect_absent) {
        CHECK(count == 0);
    } else {
        CHECK(count == 1);
        if (count == 1) {
            CHECK(strcmp(list[0].busid, "usb") == 0);
            CHECK(list[0].device.vendor_id == 0x10c4);
            CHECK(list[0].device.product_id == 0xea60);
            CHECK(list[0].device.num_interfaces == 1);
            CHECK(list[0].interfaces[0].class == 0xff);
        }
    }
    close(fd);

    /* A fresh connection for the import: the operation phase is one request
     * per connection in practice. */
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        return 1;
    }
    io.ctx = &fd;

    usbip_client_t c = {.io = io, .devid = 0, .seq = 0};
    usbip_remote_t remote;
    memset(&remote, 0, sizeof(remote));
    uint32_t status = 0xffffffffu;
    int rc = usbip_client_import(&c, "usb", &remote, &status);
    CHECK(rc == (expect_absent ? 1 : 0));
    if (expect_absent) {
        CHECK(status == USBIP_STATUS_NO_DEVICE);
        close(fd);
        if (failures != 0) {
            fprintf(stderr, "%d check(s) failed\n", failures);
            return 1;
        }
        printf("client import refused with NO_DEVICE, device list empty\n");
        return 0;
    }
    CHECK(c.devid == 0x00010002u);

    /* GET_DESCRIPTOR(DEVICE) through the client, as the gadget will do. */
    usbip_submit_t urb = {0};
    uint8_t setup[8];
    control_setup(setup, 0x80, 6, 0x0100, 18);
    memcpy(urb.setup, setup, 8);
    urb.direction = USBIP_DIR_IN;
    urb.ep = 0;
    urb.length = 18;

    uint8_t buf[64];
    size_t actual = 0;
    int32_t st = -1;
    rc = usbip_client_transfer(&c, &urb, buf, sizeof(buf), &actual, &st);
    CHECK(rc == 0);
    CHECK(st == 0);
    CHECK(actual == 18);
    CHECK(buf[0] == 18);
    CHECK((uint16_t)(buf[8] | (buf[9] << 8)) == 0x10c4);

    /* Bulk OUT, then IN: the mock echoes. */
    urb = (usbip_submit_t){0};
    urb.direction = USBIP_DIR_OUT;
    urb.ep = 1;
    urb.length = 5;
    memcpy(buf, "hello", 5);
    st = -1;
    rc = usbip_client_transfer(&c, &urb, buf, sizeof(buf), &actual, &st);
    CHECK(rc == 0);
    CHECK(st == 0);
    CHECK(actual == 5);

    urb = (usbip_submit_t){0};
    urb.direction = USBIP_DIR_IN;
    urb.ep = 2;
    urb.length = 5;
    memset(buf, 0, sizeof(buf));
    st = -1;
    rc = usbip_client_transfer(&c, &urb, buf, sizeof(buf), &actual, &st);
    CHECK(rc == 0);
    CHECK(st == 0);
    CHECK(actual == 5);
    CHECK(memcmp(buf, "hello", 5) == 0);

    /* A stall comes back as an errno, not as data. */
    urb = (usbip_submit_t){0};
    control_setup(setup, 0xc0, 0xff, 0, 1);
    memcpy(urb.setup, setup, 8);
    urb.direction = USBIP_DIR_IN;
    urb.ep = 0;
    urb.length = 1;
    st = 0;
    rc = usbip_client_transfer(&c, &urb, buf, sizeof(buf), &actual, &st);
    CHECK(rc == 0);
    CHECK(st == -32);
    CHECK(actual == 0);

    close(fd);
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("client list, import, control and bulk round-trip ok\n");
    return 0;
}
