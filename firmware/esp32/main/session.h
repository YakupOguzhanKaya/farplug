/* One USB/IP session: the operation phase (device list, import), then the data
 * phase (URBs) over the same connection.
 *
 * Transport and USB are both abstracted away so the same code runs on the
 * ESP32 (lwIP socket + usb_host) and in the host-side mock (socket + fake
 * device) used to test this against the real `usbip` tools.
 */
#pragma once

#include "usbip_proto.h"

typedef struct {
    /* Reads exactly len bytes. Returns 0 on success, -1 when the peer closed or
     * the connection failed. */
    int (*read_full)(void *ctx, void *buf, size_t len);
    /* Writes exactly len bytes. Returns 0 on success, -1 on failure. */
    int (*write_full)(void *ctx, const void *buf, size_t len);
    void *ctx;
} usbip_io_t;

typedef struct {
    /* Fills `out` for the device currently attached, or returns false when the
     * USB port is empty. Called for every device-list request, so a device
     * plugged in after the client started shows up on the next refresh. */
    bool (*describe)(void *ctx, usbip_export_t *out);

    /* Runs one URB and reports what happened.
     *
     * urb->direction is USBIP_DIR_IN or USBIP_DIR_OUT. For IN, `data` is a
     * buffer of `cap` bytes to fill; for OUT it holds urb->length bytes from
     * the client. `*actual` is the byte count transferred, `*status` is 0 or a
     * negative errno (-EPIPE for a stall).
     *
     * Returns 0 when the URB was executed (whatever the outcome), -1 when the
     * device went away and the session must end. */
    int (*transfer)(void *ctx, const usbip_submit_t *urb, uint8_t *data, size_t cap,
                    size_t *actual, int32_t *status);
} usbip_backend_t;

typedef struct {
    usbip_io_t io;
    const usbip_backend_t *backend;
    void *backend_ctx;
    /* Busid this server exports. The client asks for it by name, so it has to
     * be stable across replugs. */
    const char *busid;
    /* Buffer for one URB's payload, and the largest URB accepted. */
    uint8_t *scratch;
    size_t max_transfer;
} usbip_session_t;

/* Serves one connection to completion. Returns 0 when the peer disconnected
 * normally, -1 on a protocol or transport error. */
int usbip_serve(usbip_session_t *s);
