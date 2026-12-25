/* Isochronous replies: the payload is followed by one descriptor per packet,
 * and the client has to read them or the next reply is misaligned.
 *
 * The bytes here are assembled by hand rather than served, so the layout is
 * checked against the specification and not against our own writer. */
#include <stdio.h>
#include <string.h>

#include "client.h"
#include "usbip_proto.h"

static int failures;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                          \
        }                                                                        \
    } while (0)

struct bufio {
    uint8_t in[512];
    size_t len;
    size_t pos;
};

static int buf_read(void *ctx, void *buf, size_t n) {
    struct bufio *b = ctx;
    if (b->pos + n > b->len) {
        return -1;
    }
    memcpy(buf, b->in + b->pos, n);
    b->pos += n;
    return 0;
}

static int buf_write(void *ctx, const void *buf, size_t n) {
    (void)ctx;
    (void)buf;
    (void)n;
    return 0;
}

/* A RET_SUBMIT with `packets` descriptors after `payload_len` bytes. */
static size_t build_ret(struct bufio *b, uint32_t seq, size_t payload_len, size_t packets) {
    size_t off = 0;
    memset(b->in, 0, sizeof(b->in));
    usbip_put_u32(b->in + off, RET_SUBMIT);
    usbip_put_u32(b->in + off + 4, seq);
    usbip_put_u32(b->in + off + 20, 0); /* status */
    usbip_put_u32(b->in + off + 24, (uint32_t)payload_len);
    usbip_put_u32(b->in + off + 32, (uint32_t)packets);
    off += USBIP_CMD_HEADER_LEN;

    for (size_t i = 0; i < payload_len; i++) {
        b->in[off + i] = (uint8_t)('a' + (i % 26));
    }
    off += payload_len;

    for (size_t i = 0; i < packets; i++) {
        usbip_iso_desc_t d = {
            .offset = (uint32_t)(i * 4),
            .length = 4,
            .actual_length = 4,
            .status = 0,
        };
        usbip_encode_iso_desc(b->in + off, &d);
        off += USBIP_ISO_DESC_LEN;
    }
    b->len = off;
    b->pos = 0;
    return off;
}

static void run(uint32_t seq, size_t payload_len, size_t packets, size_t payload_in_packets) {
    struct bufio b;
    build_ret(&b, seq, payload_len, packets);

    usbip_client_t c = {
        .io = {.read_full = buf_read, .write_full = buf_write, .ctx = &b},
        .devid = 0x00010002u,
        .seq = seq - 1, /* the client bumps this before writing */
    };

    usbip_submit_t urb = {0};
    urb.ep = 1;
    urb.direction = USBIP_DIR_IN;
    urb.length = (uint32_t)payload_len;

    uint8_t data[64];
    usbip_iso_desc_t descs[4];
    size_t n_descs = 99;
    size_t actual = 0;
    int32_t status = -1;

    int rc = usbip_client_transfer_ex(&c, &urb, data, sizeof(data), &actual, &status, descs,
                                      payload_in_packets ? 4 : 0, &n_descs);
    CHECK(rc == 0);
    CHECK(status == 0);
    CHECK(actual == payload_len);
    CHECK(n_descs == (payload_in_packets ? (packets > 4 ? 4 : packets) : 0));
    if (payload_in_packets && n_descs > 0) {
        CHECK(descs[0].offset == 0);
        CHECK(descs[0].length == 4);
        CHECK(descs[0].actual_length == 4);
        CHECK(descs[0].status == 0);
        if (n_descs > 1) {
            CHECK(descs[1].offset == 4);
        }
    }
    /* The client has to consume exactly the frame, descriptors included. */
    CHECK(b.pos == b.len);
}

int main(void) {
    run(1, 8, 2, 1);

    /* More packets than the caller can hold are drained, not left behind. */
    run(1, 40, 10, 1);

    /* A caller that does not want the report still stays aligned. */
    run(1, 8, 2, 0);

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("iso replies: payload, descriptors and draining ok\n");
    return 0;
}
