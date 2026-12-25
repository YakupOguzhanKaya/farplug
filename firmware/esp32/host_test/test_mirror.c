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

static int writes;

static int write_full(void *ctx, const void *buf, size_t len) {
    writes++;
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

/* What the fake gadget records, per tag, when a completion arrives. */
struct record {
    bool done;
    int32_t status;
    size_t len;
    uint8_t data[64];
    bool unlinked;
    bool cancelled;
};

static struct record records[256];
static int completions;

static void on_complete(void *ctx, uint32_t tag, int32_t status, const uint8_t *data,
                        size_t len, const usbip_iso_desc_t *descs, size_t n_descs) {
    (void)ctx;
    (void)descs;
    (void)n_descs;
    struct record *r = &records[tag & 0xff];
    r->done = true;
    r->status = status;
    r->len = len;
    if (data != NULL && len <= sizeof(r->data)) {
        memcpy(r->data, data, len);
    }
    completions++;
}

static void on_unlinked(void *ctx, uint32_t tag, bool cancelled) {
    (void)ctx;
    records[tag & 0xff].unlinked = true;
    records[tag & 0xff].cancelled = cancelled;
}

/* Pumps replies until the record for `tag` is done (or unlinked). */
static void pump_until(usbip_mirror_t *m, uint32_t tag) {
    for (int i = 0; i < 16 && !records[tag].done && !records[tag].unlinked; i++) {
        if (usbip_mirror_pump(m) != 0) {
            CHECK(!"connection lost");
            return;
        }
    }
}

static usbip_submit_t urb_for(uint32_t ep, uint32_t direction, uint32_t length) {
    usbip_submit_t urb = {0};
    urb.ep = ep;
    urb.direction = direction;
    urb.length = length;
    return urb;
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
    usbip_mirror_t m = {
        .client = {.io = {.read_full = read_full, .write_full = write_full, .ctx = &fd}},
        .hooks = {.complete = on_complete, .unlinked = on_unlinked, .ctx = NULL},
        .buf = scratch,
        .cap = sizeof(scratch),
    };

    usbip_remote_t remote;
    memset(&remote, 0, sizeof(remote));
    uint32_t status = 0;
    int rc = usbip_client_import(&m.client, "usb", &remote, &status);
    CHECK(rc == 0);

    /* The host asks for the device descriptor; the completion carries the
     * payload and the gadget's own tag. */
    usbip_submit_t urb = urb_for(0, USBIP_DIR_IN, 18);
    setup_get_descriptor(urb.setup, 0x01, 18);
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 0x1) == 0);
    pump_until(&m, 0x1);
    CHECK(records[0x1].done);
    CHECK(records[0x1].status == 0);
    CHECK(records[0x1].len == 18);
    CHECK(records[0x1].data[0] == 18);
    CHECK((uint16_t)(records[0x1].data[8] | (records[0x1].data[9] << 8)) == 0x10c4);

    /* Host writes to the bulk OUT endpoint, then reads back the echo. */
    urb = urb_for(1, USBIP_DIR_OUT, 5);
    CHECK(usbip_mirror_submit(&m, &urb, (const uint8_t *)"hello", 5, 7) == 0);
    pump_until(&m, 7);
    CHECK(records[7].status == 0);
    CHECK(records[7].len == 5);

    urb = urb_for(2, USBIP_DIR_IN, 5);
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 8) == 0);
    pump_until(&m, 8);
    CHECK(records[8].status == 0);
    CHECK(records[8].len == 5);
    CHECK(memcmp(records[8].data, "hello", 5) == 0);

    /* The order a gadget really uses: a read is kept waiting on the device
     * before the host has written anything. The write must still go through,
     * and its echo then completes the read. */
    urb = urb_for(2, USBIP_DIR_IN, 5);
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 20) == 0);
    urb = urb_for(1, USBIP_DIR_OUT, 5);
    CHECK(usbip_mirror_submit(&m, &urb, (const uint8_t *)"world", 5, 21) == 0);
    pump_until(&m, 20);
    pump_until(&m, 21);
    CHECK(records[21].done && records[21].status == 0);
    CHECK(records[20].done && records[20].len == 5);
    CHECK(memcmp(records[20].data, "world", 5) == 0);

    /* A stall is passed through as a status, not as data. */
    urb = urb_for(0, USBIP_DIR_IN, 1);
    urb.setup[0] = 0xc0;
    urb.setup[1] = 0xff;
    urb.setup[6] = 1;
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 9) == 0);
    pump_until(&m, 9);
    CHECK(records[9].status == -32);
    CHECK(records[9].len == 0);

    /* A class request goes through untouched and the device's answer comes
     * back: this is MSC's GET_MAX_LUN. */
    urb = urb_for(0, USBIP_DIR_IN, 1);
    urb.setup[0] = 0xa1; /* class, interface, device-to-host */
    urb.setup[1] = 0xfe;
    urb.setup[6] = 1;
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 11) == 0);
    pump_until(&m, 11);
    CHECK(records[11].status == 0);
    CHECK(records[11].len == 1);
    CHECK(records[11].data[0] == 0);

    /* A gadget that claims more OUT data than it hands over is refused at
     * once, without a round trip. */
    urb = urb_for(1, USBIP_DIR_OUT, 8);
    CHECK(usbip_mirror_submit(&m, &urb, (const uint8_t *)"hi", 2, 10) == 0);
    CHECK(records[10].done);
    CHECK(records[10].status == -22);
    CHECK(records[10].len == 0);

    /* Unlinking a read that is still waiting cancels it: the server confirms,
     * and the read never completes. */
    urb = urb_for(2, USBIP_DIR_IN, 8);
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 30) == 0);
    CHECK(usbip_mirror_unlink(&m, 30) == 0);
    pump_until(&m, 30);
    CHECK(records[30].unlinked);
    CHECK(records[30].cancelled);
    for (size_t i = 0; i < USBIP_CLIENT_MAX_PENDING; i++) {
        CHECK(!m.client.pending[i].used); /* the cancelled read is forgotten */
    }
    CHECK(!records[30].done);
    urb = urb_for(1, USBIP_DIR_OUT, 3);
    CHECK(usbip_mirror_submit(&m, &urb, (const uint8_t *)"end", 3, 31) == 0);
    urb = urb_for(2, USBIP_DIR_IN, 3);
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 32) == 0);
    pump_until(&m, 31);
    pump_until(&m, 32);
    CHECK(memcmp(records[32].data, "end", 3) == 0);
    CHECK(!records[30].done);

    /* Several reads go out in one write and are answered in order. */
    static const uint32_t tags[] = {40, 41};
    urb = urb_for(2, USBIP_DIR_IN, 3);
    writes = 0;
    CHECK(usbip_mirror_submit_reads(&m, &urb, tags, 2) == 2);
    CHECK(writes == 1);
    urb = urb_for(1, USBIP_DIR_OUT, 3);
    CHECK(usbip_mirror_submit(&m, &urb, (const uint8_t *)"one", 3, 42) == 0);
    CHECK(writes == 2);
    pump_until(&m, 40);
    pump_until(&m, 42);
    CHECK(usbip_mirror_submit(&m, &urb, (const uint8_t *)"two", 3, 43) == 0);
    pump_until(&m, 41);
    pump_until(&m, 43);
    CHECK(memcmp(records[40].data, "one", 3) == 0);
    CHECK(memcmp(records[41].data, "two", 3) == 0);

    /* Clearing a halt: every read of one endpoint is cancelled, and none is
     * left to take the data that comes afterwards. */
    static const uint32_t queued[] = {0x150, 0x250, 0x350};
    urb = urb_for(2, USBIP_DIR_IN, 3);
    CHECK(usbip_mirror_submit_reads(&m, &urb, queued, 3) == 3);
    CHECK(usbip_mirror_cancel(&m, 0x51, 0xff) == 0);
    writes = 0;
    CHECK(usbip_mirror_cancel(&m, 0x50, 0xff) == 3);
    CHECK(usbip_mirror_cancel(&m, 0x50, 0xff) == 3); /* asked once is enough */
    CHECK(writes == 1);
    for (int i = 0; i < 3; i++) {
        CHECK(usbip_mirror_pump(&m) == 0);
    }
    CHECK(usbip_mirror_cancel(&m, 0x50, 0xff) == 0);
    CHECK(!records[0x50].done);
    urb = urb_for(2, USBIP_DIR_IN, 3);
    CHECK(usbip_mirror_submit(&m, &urb, NULL, 0, 0x60) == 0);
    urb = urb_for(1, USBIP_DIR_OUT, 3);
    CHECK(usbip_mirror_submit(&m, &urb, (const uint8_t *)"new", 3, 0x61) == 0);
    pump_until(&m, 0x60);
    pump_until(&m, 0x61);
    CHECK(memcmp(records[0x60].data, "new", 3) == 0);

    /* Nothing pending under a tag: nothing to send. */
    CHECK(usbip_mirror_unlink(&m, 99) == 0);

    close(fd);
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("mirror: control, bulk, pending read, stall and unlink ok\n");
    return 0;
}
