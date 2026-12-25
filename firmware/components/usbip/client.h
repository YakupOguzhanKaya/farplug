/* The client side of USB/IP, for the dongle.
 *
 * The server (session.c) exports one device; this imports it and then carries
 * URBs in both directions, so a USB gadget can sit on top and present the
 * remote device to a host that has no USB/IP driver.
 *
 * Once imported, URBs are asynchronous: any task may submit (writes are
 * serialised by io.lock), and one reader task takes the replies as they come,
 * in whatever order the device finishes them. A read pending on an idle
 * endpoint therefore never holds up a write. The blocking helpers at the end
 * are for the descriptor reads before the reader starts, and for tests.
 */
#pragma once

#include "io.h"
#include "usbip_proto.h"

#define USBIP_CLIENT_MAX_INTERFACES 8
#define USBIP_CLIENT_MAX_PENDING 64
/* Reads sent in one go; their headers fit in one TCP segment. */
#define USBIP_CLIENT_MAX_READS 24

/* One device as the server advertised it. */
typedef struct {
    usbip_device_t device;
    usbip_interface_t interfaces[USBIP_CLIENT_MAX_INTERFACES];
    char busid[USBIP_BUSID_LEN];
    char path[USBIP_PATH_LEN];
} usbip_remote_t;

/* A submitted URB waiting for its reply. A RET_SUBMIT does not say whether a
 * payload follows; only the direction remembered here does. */
typedef struct {
    uint32_t seqnum;
    uint32_t tag;
    bool in;
    bool used;
    uint32_t unlink_seq; /* of the unlink sent for it, or 0 */
} usbip_client_pending_t;

typedef struct {
    usbip_io_t io;
    /* Assigned by the server in the import reply; every URB must carry it. */
    uint32_t devid;
    uint32_t seq;
    /* Guarded by io.lock. */
    usbip_client_pending_t pending[USBIP_CLIENT_MAX_PENDING];
    /* Unlinks in flight; their reply carries the unlink's own seqnum. */
    usbip_client_pending_t unlinks[4];
    /* Gathers small messages into one write, so they share a packet. */
    uint8_t batch[USBIP_CLIENT_MAX_READS * USBIP_CMD_HEADER_LEN];
} usbip_client_t;

/* The header of one reply, before its payload is read. */
typedef struct {
    uint32_t command; /* RET_SUBMIT or RET_UNLINK */
    uint32_t seqnum;
    uint32_t tag;     /* the tag given to submit, or to send_unlink */
    bool in;
    int32_t status;
    size_t actual;    /* bytes moved; for IN, the payload that follows */
    size_t packets;   /* isochronous descriptors after the payload */
} usbip_client_reply_t;

/* Reads the device list into `out`. Returns the number found (0 is a valid
 * answer: nothing plugged in), or -1 on a protocol or transport error. */
int usbip_client_list(const usbip_io_t *io, usbip_remote_t *out, int cap);

/* Requests `busid` and, on success, leaves the connection in the data phase.
 * Returns 0 when imported, 1 when the server refused (the reason is in
 * `*status`), -1 on a transport or protocol error. */
int usbip_client_import(usbip_client_t *c, const char *busid, usbip_remote_t *out,
                        uint32_t *status);

/* Sends one URB without waiting for it. `tag` comes back with the reply. For
 * OUT, `data` holds urb->length bytes. Returns 0, or -1 when the connection
 * failed or too many URBs are pending. */
int usbip_client_submit(usbip_client_t *c, const usbip_submit_t *urb, const uint8_t *data,
                        uint32_t tag, uint32_t *seqnum);

/* Sends `count` identical IN URBs in one write, one per tag. Returns how many
 * went out (fewer when too many are pending), or -1 when the connection
 * failed. */
int usbip_client_submit_reads(usbip_client_t *c, const usbip_submit_t *urb,
                              const uint32_t *tags, size_t count);

/* Asks the server to cancel a pending URB. Its RET_UNLINK carries `*seqnum`
 * and `tag`; with ECONNRESET the URB is gone, with 0 its own reply came
 * first. */
int usbip_client_send_unlink(usbip_client_t *c, uint32_t victim, uint32_t tag,
                             uint32_t *seqnum);

/* Asks the server to cancel every pending URB whose tag, under `mask`, equals
 * `tag`. Returns how many are still pending, so call it again until that is 0
 * to know they are gone, or -1 when the connection failed. */
int usbip_client_cancel(usbip_client_t *c, uint32_t tag, uint32_t mask);

/* Reads the next reply's header. Must be followed by read_payload for that
 * reply. One task only. Returns 0, or -1 when the connection is gone or the
 * reply answers nothing we sent. */
int usbip_client_read_header(usbip_client_t *c, usbip_client_reply_t *r);

/* Reads the payload and isochronous descriptors of the reply just read. Up to
 * `cap` bytes land in `data` (NULL drops them); the rest is drained so the
 * stream stays aligned, and r->actual is clamped to what was kept. */
int usbip_client_read_payload(usbip_client_t *c, usbip_client_reply_t *r, uint8_t *data,
                              size_t cap, usbip_iso_desc_t *descs, size_t max_descs);

/* Blocking: runs one URB and waits for its reply, dropping any other reply
 * that arrives first. For use before a reader task exists. */
int usbip_client_transfer(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                          size_t cap, size_t *actual, int32_t *status);

/* The same, with the per-packet report of an isochronous transfer. `descs` may
 * be NULL to discard it; `*n_descs` is then 0. Descriptors beyond `max_descs`
 * are drained so the connection stays aligned. */
int usbip_client_transfer_ex(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                             size_t cap, size_t *actual, int32_t *status,
                             usbip_iso_desc_t *descs, size_t max_descs, size_t *n_descs);

/* Blocking: cancels `victim` and waits for the RET_UNLINK. Returns 0 when the
 * unlink was acknowledged. */
int usbip_client_unlink(usbip_client_t *c, uint32_t victim);
