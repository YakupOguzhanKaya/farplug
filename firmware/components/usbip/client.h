/* The client side of USB/IP, for the dongle.
 *
 * The server (session.c) exports one device; this imports it and then carries
 * URBs in both directions, so a USB gadget can sit on top and present the
 * remote device to a host that has no USB/IP driver.
 */
#pragma once

#include "io.h"
#include "usbip_proto.h"

#define USBIP_CLIENT_MAX_INTERFACES 8

/* One device as the server advertised it. */
typedef struct {
    usbip_device_t device;
    usbip_interface_t interfaces[USBIP_CLIENT_MAX_INTERFACES];
    char busid[USBIP_BUSID_LEN];
    char path[USBIP_PATH_LEN];
} usbip_remote_t;

typedef struct {
    usbip_io_t io;
    /* Assigned by the server in the import reply; every URB must carry it. */
    uint32_t devid;
    uint32_t seq;
} usbip_client_t;

/* Reads the device list into `out`. Returns the number found (0 is a valid
 * answer: nothing plugged in), or -1 on a protocol or transport error. */
int usbip_client_list(const usbip_io_t *io, usbip_remote_t *out, int cap);

/* Requests `busid` and, on success, leaves the connection in the data phase.
 * Returns 0 when imported, 1 when the server refused (the reason is in
 * `*status`), -1 on a transport or protocol error. */
int usbip_client_import(usbip_client_t *c, const char *busid, usbip_remote_t *out,
                        uint32_t *status);

/* Runs one URB. For OUT, `data` holds urb->length bytes; for IN it is a buffer
 * of `cap` bytes to fill. `*actual` is the transferred length and `*status` is
 * 0 or a negative errno. Returns 0 when the URB was answered, -1 when the
 * connection or the device went away. */
int usbip_client_transfer(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                          size_t cap, size_t *actual, int32_t *status);

/* The same, with the per-packet report of an isochronous transfer. `descs` may
 * be NULL to discard it; `*n_descs` is then 0. Descriptors beyond `max_descs`
 * are drained so the connection stays aligned. */
int usbip_client_transfer_ex(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                             size_t cap, size_t *actual, int32_t *status,
                             usbip_iso_desc_t *descs, size_t max_descs, size_t *n_descs);

/* Best-effort cancel of a seqnum already submitted; consumes any reply still
 * pending for it. Returns 0 when the unlink was acknowledged. */
int usbip_client_unlink(usbip_client_t *c, uint32_t victim);
