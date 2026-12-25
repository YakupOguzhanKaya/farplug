/* The control channel: a small HTTP API and a page on the dongle's own
 * address, so a script, a browser or the tray can repoint it at a different
 * server or device — and, when there is no Wi-Fi yet, set the Wi-Fi up over
 * the USB network adapter.
 *
 *   GET  /status        -> {"server":"...","busid":"...","ssid":"...",...}
 *   POST /config        server=192.168.2.144&device=printer
 *   GET  /scan          -> [{"ssid":"...","rssi":-51},..]
 *   POST /wifi          ssid=...&pass=...   (saves, then reboots)
 *   POST /wifi-forget   (erases, then reboots into setup mode)
 *   GET  /attach        present the mirrored device
 *   GET  /detach        take it away again
 *   GET  /log           recent firmware log
 *   GET  /              the page above
 */
#pragma once

#include "config.h"
#include "esp_err.h"

esp_err_t http_start(dongle_config_t *cfg);

/* Set by the bridge so /status can report whether a device is attached. */
void http_set_attached(bool attached);

/* Set by setup mode, so the page knows it is being used to configure Wi-Fi. */
void http_set_setup(bool setup);
