/* The console you get before the dongle has anything to present.
 *
 * The gadget can only be one USB device at a time, and once the mirrored
 * descriptors are installed there is no CDC interface left to type into. So
 * the console exists exactly when it is needed: at boot, when no network
 * settings have been given and there is nowhere else to put them.
 *
 *   server 192.168.2.144
 *   device printer
 *   status
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "config.h"

esp_err_t console_start(void);

/* Called before the mirrored gadget takes the USB port. */
void console_stop(void);

bool console_running(void);

/* The config the commands edit. */
void console_bind(dongle_config_t *cfg);
