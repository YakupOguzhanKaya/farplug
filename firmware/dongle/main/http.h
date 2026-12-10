/* The control channel that works with no USB gadget involved: a small HTTP API
 * on the dongle's own address, so a script or the tray can repoint it at a
 * different server or device without reflashing.
 *
 *   GET  /status   -> {"server":"...","busid":"...","attached":true}
 *   POST /config   server=192.168.2.144&device=printer
 */
#pragma once

#include "config.h"
#include "esp_err.h"

esp_err_t http_start(dongle_config_t *cfg);

/* Set by the bridge so /status can report whether a device is attached. */
void http_set_attached(bool attached);
