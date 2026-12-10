/* The pump between a USB gadget and the remote device.
 *
 * A gadget hands us what its host submitted and expects a completion back. We
 * forward the URB to the farplug server, wait for the reply, and hand the
 * result to the host side. Keeping this apart from TinyUSB means the whole
 * path — submit, completion, unlink, stalls, short reads — can be driven and
 * checked on Linux with a fake host, which is what host_test/test_mirror.c
 * does.
 *
 * Transfers are synchronous: a gadget must call submit from its own worker,
 * never from the USB interrupt.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "client.h"
#include "usbip_proto.h"

typedef struct {
    /* Called once per accepted submit, with the host's own seqnum. `data` is
     * the IN payload for a completed read and NULL otherwise; `len` is the
     * number of bytes actually moved. `descs` carries the per-packet report of
     * an isochronous transfer, and is NULL for everything else. */
    int (*complete)(void *ctx, uint32_t seq, int32_t status, const uint8_t *data,
                    size_t len, const usbip_iso_desc_t *descs, size_t n_descs);
    void *ctx;
} usbip_mirror_hooks_t;

typedef struct {
    usbip_client_t client;
    usbip_mirror_hooks_t hooks;
    /* Scratch for IN payloads; its size caps one transfer. */
    uint8_t *buf;
    size_t cap;
} usbip_mirror_t;

/* Forwards one URB. `out_data` holds the payload for an OUT transfer and is
 * ignored for IN. Returns 0 when the completion was delivered (whatever its
 * status), -1 when the session is dead. */
int usbip_mirror_submit(usbip_mirror_t *m, const usbip_submit_t *urb,
                        const uint8_t *out_data, size_t out_len);

/* Cancels a seqnum the host gave up on. Returns 0 when acknowledged. */
int usbip_mirror_unlink(usbip_mirror_t *m, uint32_t seq);
