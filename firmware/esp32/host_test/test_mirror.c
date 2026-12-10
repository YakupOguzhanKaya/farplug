/* Drives the mirror module the way a USB gadget will: a fake host submits
 * transfers and expects completions, against the same mock server.
 *
 * usage: test_mirror PORT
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
#include "mirror.h"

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

/* What the fake gadget records when a completion arrives. */
struct host {
    uint32_t seq;
    int32_t status;
    size_t len;
    uint8_t data[64];
    int completions;
    size_t descs;
    usbip_iso_desc_t desc[4];
};

static int on_complete(void *ctx, uint32_t seq, int32_t status, const uint8_t *data,
                       size_t len, const usbip_iso_desc_t *descs, size_t n_descs) {
    struct host *h = ctx;
    h->descs = n_descs;
    if (descs != NULL && n_descs <= 4) {
        memcpy(h->desc, descs, n_descs * sizeof(descs[0]));
    }
    h->seq = seq;
    h->status = status;
    h->len = len;
    h->completions++;
    if (data != NULL && len <= sizeof(h->data)) {
        memcpy(h->data, data, len);
    }
    return 0;
}

static void setup_get_descriptor(uint8_t setup[8], uint8_t type, uint16_t len) {
    setup[0] = 0x80;
    setup[1] = 6;
    setup[2] = 0;
    setup[3] = type;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = (uint8_t)(len & 0xff);
    setup[7] = (uint8_t)(len >> 8);
}

int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : USBIP_DEFAULT_PORT;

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

    uint8_t scratch[256];
    struct host host = {0};
    usbip_mirror_t m = {
        .client = {.io = {.read_full = read_full, .write_full = write_full, .ctx = &fd}},
        .hooks = {.complete = on_complete, .ctx = &host},
        .buf = scratch,
        .cap = sizeof(scratch),
    };

    usbip_remote_t remote;
    memset(&remote, 0, sizeof(remote));
    uint32_t status = 0;
    int rc = usbip_client_import(&m.client, "usb", &remote, &status);
    CHECK(rc == 0);

    /* The host asks for the device descriptor; the completion must carry the
     * payload and the host's own seqnum. */
    usbip_submit_t urb = {0};
    setup_get_descriptor(urb.setup, 0x01, 18);
    urb.seqnum = 0xabc;
    urb.ep = 0;
    urb.direction = USBIP_DIR_IN;
    urb.length = 18;

    rc = usbip_mirror_submit(&m, &urb, NULL, 0);
    CHECK(rc == 0);
    CHECK(host.completions == 1);
    CHECK(host.seq == 0xabc);
    CHECK(host.status == 0);
    CHECK(host.len == 18);
    CHECK(host.data[0] == 18);
    CHECK((uint16_t)(host.data[8] | (host.data[9] << 8)) == 0x10c4);

    /* Host writes to the bulk OUT endpoint, then reads back the echo. */
    urb = (usbip_submit_t){0};
    urb.seqnum = 7;
    urb.ep = 1;
    urb.direction = USBIP_DIR_OUT;
    urb.length = 5;
    rc = usbip_mirror_submit(&m, &urb, (const uint8_t *)"hello", 5);
    CHECK(rc == 0);
    CHECK(host.seq == 7);
    CHECK(host.status == 0);
    CHECK(host.len == 5);

    urb = (usbip_submit_t){0};
    urb.seqnum = 8;
    urb.ep = 2;
    urb.direction = USBIP_DIR_IN;
    urb.length = 5;
    rc = usbip_mirror_submit(&m, &urb, NULL, 0);
    CHECK(rc == 0);
    CHECK(host.seq == 8);
    CHECK(host.status == 0);
    CHECK(host.len == 5);
    CHECK(memcmp(host.data, "hello", 5) == 0);

    /* A stall is passed through as a status, not as data. */
    urb = (usbip_submit_t){0};
    urb.setup[0] = 0xc0;
    urb.setup[1] = 0xff;
    urb.setup[6] = 1;
    urb.seqnum = 9;
    urb.ep = 0;
    urb.direction = USBIP_DIR_IN;
    urb.length = 1;
    rc = usbip_mirror_submit(&m, &urb, NULL, 0);
    CHECK(rc == 0);
    CHECK(host.status == -32);
    CHECK(host.len == 0);

    /* A class request goes through untouched and the device's answer comes
     * back: this is MSC's GET_MAX_LUN. */
    urb = (usbip_submit_t){0};
    urb.setup[0] = 0xa1; /* class, interface, device-to-host */
    urb.setup[1] = 0xfe;
    urb.setup[4] = 0; /* interface 0 */
    urb.setup[6] = 1;
    urb.seqnum = 11;
    urb.ep = 0;
    urb.direction = USBIP_DIR_IN;
    urb.length = 1;
    rc = usbip_mirror_submit(&m, &urb, NULL, 0);
    CHECK(rc == 0);
    CHECK(host.status == 0);
    CHECK(host.len == 1);
    CHECK(host.data[0] == 0);

    /* A gadget that claims more OUT data than it hands over is refused. */
    urb = (usbip_submit_t){0};
    urb.seqnum = 10;
    urb.ep = 1;
    urb.direction = USBIP_DIR_OUT;
    urb.length = 8;
    rc = usbip_mirror_submit(&m, &urb, (const uint8_t *)"hi", 2);
    CHECK(rc == 0);
    CHECK(host.status == -22);
    CHECK(host.len == 0);

    /* Unlink of an already finished transfer is acknowledged. */
    rc = usbip_mirror_unlink(&m, 7);
    CHECK(rc == 0);

    close(fd);
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("mirror: control, bulk, stall and unlink ok\n");
    return 0;
}
