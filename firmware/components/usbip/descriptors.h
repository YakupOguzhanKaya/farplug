/* USB descriptor helpers the dongle needs.
 *
 * The dongle does not implement device classes: it fetches the remote device's
 * descriptors and presents the same ones to its own host, which then binds the
 * driver the device was designed for. Two things have to be adjusted on the
 * way through, and both are pure functions so they can be tested on Linux:
 *
 *   - the endpoint addresses, which must be ones this gadget can serve, and
 *   - wMaxPacketSize, which cannot exceed 64 on a full-speed device.
 *
 * Nothing here includes ESP-IDF headers.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define USB_DESC_MAX_ENDPOINTS 8

typedef struct {
    uint8_t interface;
    bool bulk_only; /* on a mass-storage interface that speaks Bulk-Only Transport */
    uint8_t attributes; /* bmAttributes: transfer type in the low bits */
    uint8_t address;    /* bEndpointAddress as the remote device reports it */
    uint16_t max_packet;
    uint8_t interval;
} usb_endpoint_info_t;

typedef struct {
    uint8_t n_interfaces;
    uint8_t n_endpoints;
    usb_endpoint_info_t endpoints[USB_DESC_MAX_ENDPOINTS];
} usb_config_info_t;

/* DESCRIPTOR lengths, for the type byte. */
#define USB_DT_DEVICE 0x01
#define USB_DT_CONFIG 0x02
#define USB_DT_STRING 0x03
#define USB_DT_INTERFACE 0x04
#define USB_DT_ENDPOINT 0x05

/* bmAttributes transfer types. */
#define USB_XFER_CONTROL 0
#define USB_XFER_ISOCHRONOUS 1
#define USB_XFER_BULK 2
#define USB_XFER_INTERRUPT 3

/* Walks a configuration descriptor and summarises its endpoints. False when the
 * blob is truncated or a descriptor claims a length of zero. */
bool usb_parse_config(const uint8_t *blob, size_t len, usb_config_info_t *out);

/* Rewrites the endpoint addresses in a copy of the configuration descriptor,
 * assigning them in the order they appear from `addresses` (only the low four
 * bits; the direction bit is preserved). Also clamps wMaxPacketSize to the
 * full-speed maximum. `addresses` must cover every endpoint in the blob.
 * Returns false when it does not, or when the blob cannot be walked. */
bool usb_rewrite_endpoints(uint8_t *blob, size_t len, const uint8_t *addresses,
                           size_t count);

/* Recognises a Bulk-Only Transport command block and reports how much data
 * follows it, to the host (`in_left`) or from it (`out_left`). */
bool usb_bot_command(const uint8_t *packet, size_t len, uint32_t *in_left,
                     uint32_t *out_left);

/* Counts a reply of `len` bytes against what the host still expects, and says
 * whether a zero-length packet must follow it. A host that got everything it
 * asked for has already ended the transfer, and would take the extra packet as
 * an empty status block. */
bool usb_bot_needs_zlp(uint32_t *in_left, size_t len, size_t max_packet);
