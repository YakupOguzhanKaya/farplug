/* farplug dongle: presents a remote USB device to the host it is plugged into.
 *
 * The ESP32-S3 here is a USB *device*, not a host. It attaches to a farplug
 * server over Wi-Fi and mirrors the remote device's descriptors, so the host
 * binds its own driver and never needs USB/IP (issue #42).
 *
 * Current state: the server side is finished, the dongle reaches the server,
 * imports the device and reads its descriptors. The TinyUSB gadget that
 * presents them is the next piece.
 */
#include "esp_err.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "bridge.h"
#include "config.h"
#include "console.h"
#include "http.h"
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

    ESP_ERROR_CHECK(dongle_wifi_connect());

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip) == ESP_OK) {
        ESP_LOGI(TAG, "control API at http://" IPSTR "/status", IP2STR(&ip.ip));
    }

    ESP_ERROR_CHECK(http_start(&cfg));

    /* The console exists until the gadget takes the port: once a device is
     * presented there is no CDC interface left to type into. */
    console_bind(&cfg);
    console_start();

    bridge_start(&cfg);
}
