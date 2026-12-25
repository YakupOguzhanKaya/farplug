/* Setup mode: the dongle with no Wi-Fi configured comes up as a USB network
 * adapter instead of a mirrored device.
 *
 * The host gets an address from a DHCP server on the board and the setup page
 * is at http://192.168.4.1/ — no Wi-Fi, no hotspot, no IP to look up. Saving
 * credentials there reboots the board into normal mode.
 */
#pragma once

#include "config.h"

void setup_run(dongle_config_t *cfg);
