/* farplug dongle: presents a remote USB device to the host it is plugged into.
 *
 * The ESP32-S3 here is a USB *device*, not a host. It attaches to a farplug
 * server over Wi-Fi and mirrors the remote device's descriptors, so the host
 * binds its own driver and never needs USB/IP (issue #42).
 *
 * Three things can own the single USB port, in this order of preference:
 * the setup network adapter (no Wi-Fi configured, or it could not be joined),
 * the console, and the mirrored device. Only one at a time, so the setup mode
 * runs instead of everything else.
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
#include "led.h"
#include "logudp.h"
#include "sdkconfig.h"
#include "logring.h"
#include "setup.h"
#include "wifi.h"

static const char *TAG = "dongle";

/* Enough attempts that a router that is still booting is not mistaken for
 * wrong credentials, few enough that a typo does not waste minutes. */
#define JOIN_ATTEMPTS 3
#define JOIN_TIMEOUT_MS 20000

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
    led_init(CONFIG_DONGLE_LED_BRIGHTNESS);

    /* Nothing set up yet: no network to join, so hand the USB port to the
     * setup adapter and let the host open http://192.168.4.1/. */
    if (!config_has_wifi(&cfg)) {
        led_state(DONGLE_LED_SETUP);
        setup_run(&cfg);
        return;
    }

    console_bind(&cfg);
    console_start();

    ESP_LOGI(TAG, "waiting for Wi-Fi");
    /* Amber, not blue, unless there is a server to reach: joining Wi-Fi is not
     * connecting to anything, and claiming otherwise makes the light lag
     * behind reality by however long the join takes. */
    led_state(cfg.server[0] != 0 ? DONGLE_LED_CONNECTING : DONGLE_LED_DETACHED);
    for (int attempt = 0; attempt < JOIN_ATTEMPTS; attempt++) {
        if (wifi_connect(cfg.ssid, cfg.pass, JOIN_TIMEOUT_MS) == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "cannot join %s (attempt %d of %d)", cfg.ssid, attempt + 1,
                 JOIN_ATTEMPTS);
    }

    /* Saved credentials that do not work would otherwise leave the board
     * silent forever. Give the port to the setup adapter instead. */
    if (!wifi_connected()) {
        ESP_LOGE(TAG, "no Wi-Fi: falling back to setup mode");
        led_state(DONGLE_LED_SETUP);
        console_stop();
        setup_run(&cfg);
        return;
    }

    logudp_start(3333);

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip) == ESP_OK) {
        ESP_LOGI(TAG, "control API at http://" IPSTR "/", IP2STR(&ip.ip));
    }

    /* The control API is useful but not essential; a failure here must not
     * take the dongle down with it. */
    esp_err_t http_err = http_start(&cfg);
    if (http_err != ESP_OK) {
        ESP_LOGE(TAG, "http_start: %s", esp_err_to_name(http_err));
    }

    bridge_start(&cfg);
}
