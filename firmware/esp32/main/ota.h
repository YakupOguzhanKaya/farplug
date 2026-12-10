/* Firmware updates over Wi-Fi.
 *
 * The board may be somewhere inconvenient, so reflashing it should not mean
 * finding it and holding BOOT. POST the .bin to /update and it writes the next
 * OTA slot, switches the boot partition and restarts.
 *
 * There is no authentication, exactly like the USB/IP port: this belongs on a
 * trusted network. Anyone who can reach the port can replace the firmware.
 */
#pragma once

#include "esp_err.h"

esp_err_t ota_start(int port);
