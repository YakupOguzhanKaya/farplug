/* Drives one import and a few URBs against the mock server, so the data phase
 * is exercised without root and without vhci_hcd.
 *
 * It does the import, then GET_DESCRIPTOR, a bulk OUT and a bulk IN. */
#define _POSIX_C_SOURCE 200809L /* nanosleep under -std=c11 on glibc */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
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

/* Which seqnums are reads: a RET_SUBMIT does not say, the client remembers. */
static uint32_t in_seqs[64];
static size_t in_count;
static size_t last_actual;

/* Sends a CMD_SUBMIT without waiting for its reply; returns its seqnum. */
static uint32_t send_submit(int fd, uint32_t ep, uint32_t direction, const uint8_t setup[8],
                            const uint8_t *data, size_t len) {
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
    if (direction == USBIP_DIR_IN) {
        in_seqs[in_count++ % 64] = s;
    }
    return s;
}

static uint32_t send_unlink(int fd, uint32_t victim) {
    uint8_t hdr[USBIP_CMD_HEADER_LEN] = {0};
    uint32_t s = ++seq;
    usbip_put_u32(hdr, CMD_UNLINK);
    usbip_put_u32(hdr + 4, s);
    usbip_put_u32(hdr + 8, 0x00010002);
    usbip_put_u32(hdr + 20, victim);
    write_full(fd, hdr, sizeof(hdr));
    return s;
}


static bool is_in(uint32_t s) {
    for (size_t i = 0; i < in_count; i++) {
        if (in_seqs[i] == s) {
            return true;
        }
    }
    return false;
}

/* Reads one data-phase reply; returns its command, or 0 on a closed socket. */
static uint32_t read_reply(int fd, uint32_t *seqnum, int32_t *status, uint8_t *data,
                           size_t cap) {
    uint8_t hdr[USBIP_CMD_HEADER_LEN];
    if (read_full(fd, hdr, sizeof(hdr)) != 0) {
        return 0;
    }
    *seqnum = usbip_get_u32(hdr + 4);
    *status = (int32_t)usbip_get_u32(hdr + 20);
    last_actual = 0;
    if (usbip_get_u32(hdr) == RET_SUBMIT) {
        last_actual = usbip_get_u32(hdr + 24);
        if (is_in(*seqnum) && last_actual > 0) {
            CHECK(last_actual <= cap);
            if (last_actual > cap) {
                return 0;
            }
            read_full(fd, data, last_actual);
        }
    }
    return usbip_get_u32(hdr);
}

static int dial(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        exit(1);
    }
    return fd;
}

/* Imports "usb" on a fresh connection; returns the reply status. */
static uint32_t import(int fd) {
    uint8_t req[USBIP_OP_HEADER_LEN + USBIP_BUSID_LEN] = {0};
    usbip_put_op_header(req, OP_REQ_IMPORT, 0);
    memcpy(req + USBIP_OP_HEADER_LEN, "usb", 3);
    write_full(fd, req, sizeof(req));
    uint8_t reply[USBIP_OP_HEADER_LEN + USBIP_DEVICE_LEN];
    if (read_full(fd, reply, USBIP_OP_HEADER_LEN) != 0) {
        return 0xffffffffu;
    }
    uint32_t st = usbip_op_status(reply);
    if (st == USBIP_STATUS_OK) {
        read_full(fd, reply + USBIP_OP_HEADER_LEN, USBIP_DEVICE_LEN);
    }
    return st;
}

/* Sends a CMD_SUBMIT and returns the reply. `data` is the OUT payload on the
 * way out and the IN payload on the way back. */
static size_t submit(int fd, uint32_t ep, uint32_t direction, const uint8_t setup[8],
                     uint8_t *data, size_t len, int32_t *status) {
    uint32_t s = send_submit(fd, ep, direction, setup, data, len);
    uint32_t got;
    CHECK(read_reply(fd, &got, status, data, len) == RET_SUBMIT);
    CHECK(got == s);
    return last_actual;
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
    /* Every length here comes from the wire, so none of it may be trusted:
     * a server that closes early used to leave `info` uninitialised and the
     * reply length arbitrary, which then indexed a wild address. */
    if (read_full(fd, info, USBIP_OP_HEADER_LEN + 4) != 0) {
        fprintf(stderr, "server closed during the info request\n");
        close(fd);
        return 1;
    }
    CHECK(usbip_op_code(info) == OP_REP_INFO);
    uint32_t info_len = usbip_get_u32(info + USBIP_OP_HEADER_LEN);
    if (info_len == 0 || info_len > sizeof(info) - USBIP_OP_HEADER_LEN - 8) {
        fprintf(stderr, "info reply of %u bytes does not fit\n", info_len);
        close(fd);
        return 1;
    }
    if (read_full(fd, info + USBIP_OP_HEADER_LEN + 4, info_len) != 0) {
        fprintf(stderr, "info reply ended early\n");
        close(fd);
        return 1;
    }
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

    /* Unlink of a seqnum that already finished is acknowledged with 0, under
     * the unlink's own seqnum: that is what the client matches. */
    uint32_t unlink_seq = send_unlink(fd, 1);
    uint32_t rs;
    int32_t rst;
    CHECK(read_reply(fd, &rs, &rst, NULL, 0) == RET_UNLINK);
    CHECK(rs == unlink_seq);
    CHECK(rst == 0);

    /* A read waits on an idle endpoint without holding anything else up: the
     * write behind it goes through, and its data then completes the read. */
    uint32_t read_seq = send_submit(fd, 2, USBIP_DIR_IN, NULL, NULL, 4);
    memcpy(payload, "ping", 4);
    uint32_t write_seq = send_submit(fd, 1, USBIP_DIR_OUT, NULL, payload, 4);
    bool got_read = false, got_write = false;
    for (int i = 0; i < 2; i++) {
        uint8_t in[16] = {0};
        size_t actual = 0;
        CHECK(read_reply(fd, &rs, &rst, in, sizeof(in)) == RET_SUBMIT);
        actual = last_actual;
        CHECK(rst == 0);
        if (rs == read_seq) {
            got_read = actual == 4 && memcmp(in, "ping", 4) == 0;
        } else if (rs == write_seq) {
            got_write = actual == 4;
        }
    }
    CHECK(got_read);
    CHECK(got_write);

    /* Unlinking a read that is still waiting cancels it: ECONNRESET under the
     * unlink's seqnum, and no reply for the read, ever. */
    uint32_t victim = send_submit(fd, 2, USBIP_DIR_IN, NULL, NULL, 8);
    unlink_seq = send_unlink(fd, victim);
    CHECK(read_reply(fd, &rs, &rst, NULL, 0) == RET_UNLINK);
    CHECK(rs == unlink_seq);
    CHECK(rst == -104);
    memcpy(payload, "after", 5);
    write_seq = send_submit(fd, 1, USBIP_DIR_OUT, NULL, payload, 5);
    read_seq = send_submit(fd, 2, USBIP_DIR_IN, NULL, NULL, 5);
    for (int i = 0; i < 2; i++) {
        uint8_t in[16] = {0};
        CHECK(read_reply(fd, &rs, &rst, in, sizeof(in)) == RET_SUBMIT);
        CHECK(rs == write_seq || rs == read_seq);
        if (rs == read_seq) {
            CHECK(last_actual == 5 && memcmp(in, "after", 5) == 0);
        }
    }

    /* One device, one client: a second import is refused while this one
     * holds it. */
    int other = dial(port);
    CHECK(import(other) == USBIP_STATUS_DEVICE_BUSY);
    close(other);

    /* Unplugging the device ends the session: the connection closes, and the
     * device can be imported again afterwards. */
    uint8_t unplug[8] = {0x40, 0xee, 0, 0, 0, 0, 0, 0};
    send_submit(fd, 0, USBIP_DIR_OUT, unplug, NULL, 0);
    CHECK(read_full(fd, payload, 1) != 0);
    close(fd);
    fd = -1;
    for (int attempt = 0; attempt < 50; attempt++) {
        other = dial(port);
        uint32_t st = import(other);
        close(other);
        if (st == USBIP_STATUS_OK) {
            break;
        }
        CHECK(st == USBIP_STATUS_DEVICE_BUSY);
        nanosleep(&(struct timespec){.tv_nsec = 20 * 1000 * 1000}, NULL);
        if (attempt == 49) {
            CHECK(!"device never released after the unplug");
        }
    }

    if (fd >= 0) {
        close(fd);
    }
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("import, descriptors, bulk, pending reads, unlink, busy and unplug ok\n");
    return 0;
}
