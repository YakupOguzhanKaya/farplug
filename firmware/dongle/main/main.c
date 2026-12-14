/* farplug dongle: presents a remote USB device to the host it is plugged into.
 *
 * The ESP32-S3 here is a USB *device*, not a host. It attaches to a farplug
 * server over Wi-Fi and mirrors the remote device's descriptors, so the host
 * binds its own driver and never needs USB/IP (issue #42).
 *
 * Order matters. The console comes up before Wi-Fi, because it is the only
 * channel that shows what the firmware is doing while the network is being
 * sorted out; it is released the moment the mirrored gadget needs the port.
 */
#include "esp_err.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "bridge.h"
#include "config.h"
#include "console.h"
#include "http.h"
#include "logudp.h"
#include "logring.h"
#include "wifi.h"

static const char *TAG = "dongle";

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    static dongle_config_t cfg;
    config_load(&cfg);

    logring_start();

    console_bind(&cfg);
    console_start();

    ESP_LOGI(TAG, "waiting for Wi-Fi");
    ESP_ERROR_CHECK(dongle_wifi_connect());
    logudp_start(3333);

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip) == ESP_OK) {
        ESP_LOGI(TAG, "control API at http://" IPSTR "/status", IP2STR(&ip.ip));
    }

    /* The control API is useful but not essential; a failure here must not
     * take the dongle down with it. */
    esp_err_t http_err = http_start(&cfg);
    if (http_err != ESP_OK) {
        ESP_LOGE(TAG, "http_start: %s", esp_err_to_name(http_err));
    }

    bridge_start(&cfg);
}
