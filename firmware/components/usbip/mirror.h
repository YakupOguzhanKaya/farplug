/* The pump between a USB gadget and the remote device.
 *
 * A gadget hands us what its host sent and gets the device's answer back
 * later, tagged so it knows which endpoint it belongs to. Submitting never
 * waits; a reader task calls usbip_mirror_pump() in a loop and the completions
 * come out of that. So a read the device has nothing for yet (a disk waiting
 * for its next command, a serial port with nothing to say) does not hold up
 * the write that would give it something.
 *
 * Keeping this apart from TinyUSB means the whole path — submit, completion,
 * unlink, stalls, short reads — can be driven and checked on Linux with a fake
 * host, which is what host_test/test_mirror.c does.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "client.h"
#include "usbip_proto.h"

typedef struct {
    /* Called from usbip_mirror_pump() once per submitted URB, with the tag it
     * was submitted with. `data` is the IN payload (NULL for OUT), `len` the
     * bytes moved. `descs` is the per-packet report of an isochronous
     * transfer, NULL otherwise. */
    void (*complete)(void *ctx, uint32_t tag, int32_t status, const uint8_t *data,
                     size_t len, const usbip_iso_desc_t *descs, size_t n_descs);
    /* Called when the server answers an unlink: `cancelled` means the URB
     * with that tag is gone and will not complete. Optional. */
    void (*unlinked)(void *ctx, uint32_t tag, bool cancelled);
    void *ctx;
} usbip_mirror_hooks_t;

typedef struct {
    usbip_client_t client;
    usbip_mirror_hooks_t hooks;
    /* Receives IN payloads; its size caps one transfer. */
    uint8_t *buf;
    size_t cap;
} usbip_mirror_t;

/* Sends one URB. `out_data` holds the payload for OUT and is ignored for IN.
 * A gadget that hands over less than it claims gets EINVAL through complete,
 * straight away. Returns 0, or -1 when the session is dead. */
int usbip_mirror_submit(usbip_mirror_t *m, const usbip_submit_t *urb,
                        const uint8_t *out_data, size_t out_len, uint32_t tag);

/* Sends the same IN URB once per tag, in a single write. Returns how many went
 * out, or -1 when the session is dead. */
int usbip_mirror_submit_reads(usbip_mirror_t *m, const usbip_submit_t *urb,
                              const uint32_t *tags, size_t count);

/* Cancels the pending URB submitted with `tag`. Returns 0 when the request
 * went out, or when nothing with that tag is pending. */
int usbip_mirror_unlink(usbip_mirror_t *m, uint32_t tag);

/* Cancels every pending URB whose tag equals `tag` under `mask`. Returns how
 * many the server has not confirmed yet, or -1 when the session is dead. */
int usbip_mirror_cancel(usbip_mirror_t *m, uint32_t tag, uint32_t mask);

/* Waits for the next reply and dispatches it. One task only. Returns 0, or -1
 * when the connection is gone. */
int usbip_mirror_pump(usbip_mirror_t *m);
