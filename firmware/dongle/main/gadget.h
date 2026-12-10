/* The gadget: present the remote device's own descriptors to the host, and
 * forward what the host sends to the real device.
 *
 * This is the piece that removes the class problem. The host binds whatever
 * driver the descriptors describe — printer, disk, serial adapter — so there
 * is no per-class code here, only the descriptors fetched from the remote
 * device and the endpoint mapping between the two addresses.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "mirror.h"

#define GADGET_MAX_ENDPOINTS 8

/* One endpoint, as we present it and as the device reports it. */
typedef struct {
    uint8_t mirror; /* bEndpointAddress in the mirrored descriptor */
    uint8_t remote; /* bEndpointAddress on the real device */
    uint8_t type;   /* USB_XFER_BULK or USB_XFER_INTERRUPT */
    uint16_t max_packet;
} gadget_endpoint_t;

/* Copies the descriptors and the endpoint map. Kept until the next device. */
esp_err_t gadget_store(const uint8_t *device, size_t device_len, const uint8_t *config,
                       size_t config_len, const gadget_endpoint_t *endpoints,
                       size_t n_endpoints, const char *manufacturer, const char *product,
                       const char *serial);

/* Imports the remote device and installs the gadget on top of it. */
esp_err_t gadget_install(usbip_mirror_t *mirror);

/* Takes the gadget down, so the next device can be presented. */
void gadget_uninstall(void);
