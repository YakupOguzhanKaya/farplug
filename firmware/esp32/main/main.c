/* The ESP32 side of farplug: a USB/IP server with one USB port.
 *
 * The device plugged into the board is exported under a fixed busid, so a
 * client can attach it with `farplug --server <ip> attach usb` and swapping the
 * device does not change anything on the client.
 */
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "net.h"
#include "ota.h"
#include "usbdev.h"

static const char *TAG = "farplug";

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* The USB host has to be up before the first client can import anything;
     * Wi-Fi joining in parallel is fine because we only listen once it is up. */
    ESP_ERROR_CHECK(usbdev_init());

    ESP_LOGI(TAG, "waiting for Wi-Fi");
    ESP_ERROR_CHECK(wifi_connect());

    ESP_ERROR_CHECK(ota_start(80));

    ESP_LOGI(TAG, "starting the USB/IP server on port %d", CONFIG_FARPLUG_PORT);
    net_start(CONFIG_FARPLUG_PORT);
}
