/* The gadget: present the remote device's own descriptors to the host.
 *
 * This is the piece that removes the class problem. The host binds whatever
 * driver the descriptors describe — a printer, a disk, a serial adapter — so
 * there is no per-class code here, only the descriptors fetched from the
 * remote device.
 *
 * State: the descriptors install and the host enumerates. Forwarding the
 * endpoints needs a TinyUSB class driver: usbd_app_driver_get_cb() is the hook
 * (it lives in TinyUSB's usbd_pvt.h, a private header the component does not
 * export, so the include path has to be added by hand), and mirror.c is the
 * pump it would call.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Copies what the remote device reported. Kept until the next device change. */
esp_err_t gadget_store_descriptors(const uint8_t *device, size_t device_len,
                                   const uint8_t *config, size_t config_len,
                                   const char *manufacturer, const char *product,
                                   const char *serial);

/* (Re)installs the USB device stack with the stored descriptors. */
esp_err_t gadget_install(void);

/* Takes the gadget down, so the descriptors of the next device can be used. */
void gadget_uninstall(void);
