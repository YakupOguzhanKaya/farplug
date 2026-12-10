/* Wi-Fi, station mode, shared by everything that needs the network. */
#pragma once

#include "esp_err.h"

esp_err_t dongle_wifi_connect(void);
