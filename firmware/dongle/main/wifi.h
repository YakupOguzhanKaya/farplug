/* Wi-Fi for the dongle: one station interface, joined with credentials that
 * come from NVS, and a scan the setup page uses to list what is around. */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

/* Netif, event loop and driver are up, in station mode, not joined to
 * anything. Safe to call more than once. */
esp_err_t wifi_start(void);

/* Joins `ssid` and waits up to `timeout_ms` for an address. */
esp_err_t wifi_connect(const char *ssid, const char *pass, int timeout_ms);

bool wifi_connected(void);

/* Nearby networks as JSON, strongest first: [{"ssid":"..","rssi":-51},..].
 * Returns the length written, or 0 while the scan is unavailable. */
size_t wifi_scan_json(char *buf, size_t cap);
