/* Logs over the network.
 *
 * The dongle cannot keep a USB console and be a USB device at the same time:
 * TinyUSB and the USB-Serial/JTAG console fight over the same PHY. That leaves
 * no way to see what the firmware thinks while it is being a device, so while
 * debugging it can shout its logs to the LAN instead.
 *
 * Broadcast on UDP 3333, because the board may not know where anyone listens:
 *   nc -u -l 3333
 */
#pragma once

#include "esp_err.h"

esp_err_t logudp_start(unsigned port);
void logudp_stop(void);
