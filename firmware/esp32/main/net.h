/* Wi-Fi station bring-up, and the small amount of network plumbing the
 * USB/IP server needs. */
#pragma once

#include "esp_err.h"

esp_err_t wifi_connect(void);

void net_start(int port);
