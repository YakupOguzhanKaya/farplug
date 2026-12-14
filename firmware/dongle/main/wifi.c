#include "wifi.h"

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *TAG = "wifi";
#define GOT_IP BIT0

static EventGroupHandle_t s_events;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "dropped, reconnecting");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_events, GOT_IP);
    }
}

esp_err_t dongle_wifi_connect(void) {
    s_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));

    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid, CONFIG_DONGLE_WIFI_SSID, sizeof(wc.sta.ssid));
    strncpy((char *)wc.sta.password, CONFIG_DONGLE_WIFI_PASSWORD, sizeof(wc.sta.password));
    /* The access point runs WPA2/WPA3 transition mode; a station that cannot
     * do PMF often fails to reach the auth stage at all. */
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    /* Home routers commonly run WPA2/WPA3 transition mode, which advertises
     * PMF; a station that says it cannot do it often fails to associate. */
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* What the access point actually offers, so a failure is not a guess. */
    wifi_scan_config_t scan = {0};
    scan.ssid = (uint8_t *)CONFIG_DONGLE_WIFI_SSID;
    scan.show_hidden = true;
    if (esp_wifi_scan_start(&scan, true) == ESP_OK) {
        uint16_t n = 4;
        wifi_ap_record_t rec[4];
        if (esp_wifi_scan_get_ap_records(&n, rec) == ESP_OK) {
            for (uint16_t i = 0; i < n; i++) {
                ESP_LOGI(TAG, "AP %s ch %u rssi %d auth %d pairwise %d group %d phy11ax %d",
                         rec[i].ssid, rec[i].primary, rec[i].rssi, rec[i].authmode,
                         rec[i].pairwise_cipher, rec[i].group_cipher, rec[i].phy_11ax);
            }
        }
    }

    ESP_ERROR_CHECK(esp_wifi_connect());

    xEventGroupWaitBits(s_events, GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);
    ESP_LOGI(TAG, "connected");
    return ESP_OK;
}
