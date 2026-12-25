/* The USB host side: enumerates the one device plugged into the board and
 * executes URBs on it.
 *
 * Everything vhci_hcd sends is forwarded as-is, so no class driver is involved:
 * a printer, a flash drive and a serial adapter all take the same path.
 */
#pragma once

#include "esp_err.h"
#include "session.h"

esp_err_t usbdev_init(void);

/* Backend for session.c. */
const usbip_backend_t *usbdev_backend(void);

/* Buffer for one URB payload, shared by all sessions. */
uint8_t *usbdev_scratch(void);
size_t usbdev_scratch_size(void);
