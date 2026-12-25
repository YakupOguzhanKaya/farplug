/* One USB/IP session: the operation phase (device list, import), then the data
 * phase (URBs) over the same connection.
 *
 * Transport and USB are both abstracted away so the same code runs on the
 * ESP32 (lwIP socket + usb_host) and in the host-side mock (socket + fake
 * device) used to test this against the real `usbip` tools.
 *
 * URBs are asynchronous, as they are on a real host controller: the client
 * keeps reads pending on idle endpoints (a keyboard, a serial adapter's
 * receive side, a printer's status channel) and expects writes and control
 * requests to go through meanwhile. The session therefore only starts each URB
 * and replies whenever the backend reports it finished.
 */
#pragma once

#include <stdatomic.h>
#include <stdint.h>

#include "io.h"
#include "usbip_proto.h"

/* URBs a client may have in flight at once. Linux keeps a handful per
 * endpoint; this is far above what one device uses. */
#define USBIP_SESSION_MAX_INFLIGHT 48

/* What submit returns when the device is gone and the session must end. */
#define USBIP_SUBMIT_GONE INT32_MIN

typedef struct usbip_session usbip_session_t;

typedef struct {
    /* Fills `out` for the device currently attached, or returns false when the
     * USB port is empty. Called for every device-list request, so a device
     * plugged in after the client started shows up on the next refresh. */
    bool (*describe)(void *ctx, usbip_export_t *out);

    /* Gives the device to `s`. False when another session already has it: one
     * device, one client. */
    bool (*claim)(void *ctx, usbip_session_t *s);

    /* Takes it back. Once this returns, the backend never calls
     * usbip_session_complete() for `s` again. */
    void (*release)(void *ctx, usbip_session_t *s);

    /* Starts one URB. For OUT, `data` holds urb->length bytes and may be reused
     * as soon as this returns.
     *
     * Returns 0 when the URB is under way: its result is reported later with
     * usbip_session_complete(), from any task, possibly before submit itself
     * returns. A negative errno means it never started and is answered with
     * that status; USBIP_SUBMIT_GONE ends the session. */
    int32_t (*submit)(void *ctx, usbip_session_t *s, const usbip_submit_t *urb,
                      const uint8_t *data);

    /* Asks for a started URB to be abandoned. The session has already answered
     * the client; whatever the backend reports for it afterwards is dropped. */
    void (*cancel)(void *ctx, usbip_session_t *s, uint32_t seqnum);
} usbip_backend_t;

typedef struct {
    uint32_t seqnum;
    bool used;
    bool in;
    bool unlinked;
} usbip_inflight_t;

struct usbip_session {
    usbip_io_t io;
    const usbip_backend_t *backend;
    void *backend_ctx;
    /* Busid this server exports. The client asks for it by name, so it has to
     * be stable across replugs. */
    const char *busid;
    /* Holds one OUT payload while it is handed to the backend; its size caps
     * one URB. */
    uint8_t *scratch;
    size_t max_transfer;

    /* Owned by session.c, guarded by io.lock. */
    usbip_inflight_t inflight[USBIP_SESSION_MAX_INFLIGHT];
    atomic_bool aborted;
};

/* Serves one connection to completion. Returns 0 when the peer disconnected
 * normally, -1 on a protocol or transport error. */
int usbip_serve(usbip_session_t *s);

/* Reports a URB the backend finished. `data` is the IN payload and is ignored
 * for OUT. Safe from any task while the session holds the device. */
void usbip_session_complete(usbip_session_t *s, uint32_t seqnum, int32_t status,
                            const uint8_t *data, size_t actual);

/* Ends the session from outside, e.g. when the device was unplugged: the
 * client sees the connection close and reattaches later. */
void usbip_session_abort(usbip_session_t *s);
