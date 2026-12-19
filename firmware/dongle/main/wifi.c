#include "wifi.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *TAG = "wifi";
#define GOT_IP BIT0

/* What the access point actually offers, so a failure is not a guess. */
#define SCAN_MAX 12

static EventGroupHandle_t s_events;
static volatile bool s_started;
static volatile bool s_joined;
static volatile bool s_retry;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_joined = false;
        xEventGroupClearBits(s_events, GOT_IP);
        if (s_retry) {
            ESP_LOGW(TAG, "dropped, reconnecting");
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_joined = true;
        xEventGroupSetBits(s_events, GOT_IP);
    }
}

/* esp_netif and the default event loop are process-wide, and a setup run
 * starts them too; a second init is a no-op, not an error. */
static void init_once(esp_err_t err, const char *what) {
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "%s: %s", what, esp_err_to_name(err));
    }
}

esp_err_t wifi_start(void) {
    if (s_started) {
        return ESP_OK;
    }
    s_events = xEventGroupCreate();
    if (s_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    init_once(esp_netif_init(), "esp_netif_init");
    init_once(esp_event_loop_create_default(), "event loop");
    if (esp_netif_create_default_wifi_sta() == NULL) {
        ESP_LOGE(TAG, "no station netif");
        return ESP_FAIL;
    }

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init_once(esp_wifi_init(&init), "esp_wifi_init");
    init_once(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL),
              "wifi handler");
    init_once(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL),
              "ip handler");
    init_once(esp_wifi_set_mode(WIFI_MODE_STA), "sta mode");
    init_once(esp_wifi_start(), "wifi start");
    /* Modem sleep delays every packet until the next beacon, which turns each
     * 1 KiB USB/IP round trip into tens of milliseconds. This is the mirrored
     * device's data path, and the board is USB powered, so stay awake. */
    init_once(esp_wifi_set_ps(WIFI_PS_NONE), "wifi ps");

    s_started = true;
    return ESP_OK;
}

esp_err_t wifi_connect(const char *ssid, const char *pass, int timeout_ms) {
    if (ssid == NULL || ssid[0] == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = wifi_start();
    if (err != ESP_OK) {
        return err;
    }

    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strncpy((char *)wc.sta.password, pass != NULL ? pass : "", sizeof(wc.sta.password));
    /* Home routers commonly run WPA2/WPA3 transition mode, which advertises
     * PMF; a station that says it cannot do it often fails to associate. */
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;

    xEventGroupClearBits(s_events, GOT_IP);
    s_retry = true;
    err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "joining %s", ssid);
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "connect: %s", esp_err_to_name(err));
        return err;
    }

    EventBits_t bits = xEventGroupWaitBits(s_events, GOT_IP, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    if ((bits & GOT_IP) == 0) {
        ESP_LOGE(TAG, "no address from %s", ssid);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

bool wifi_connected(void) {
    return s_joined;
}

static void json_escape(char *dst, size_t cap, const char *src) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p != 0 && n + 1 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            if (n + 2 >= cap) {
                break;
            }
            dst[n++] = '\\';
        }
        dst[n++] = (char)*p;
    }
    dst[n] = 0;
}

size_t wifi_scan_json(char *buf, size_t cap) {
    if (buf == NULL || cap < 3 || !s_started) {
        return 0;
    }
    wifi_scan_config_t scan = {0};
    scan.show_hidden = false;
    esp_err_t err = esp_wifi_scan_start(&scan, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan: %s", esp_err_to_name(err));
        return 0;
    }

    uint16_t n = SCAN_MAX;
    wifi_ap_record_t rec[SCAN_MAX];
    if (esp_wifi_scan_get_ap_records(&n, rec) != ESP_OK) {
        return 0;
    }

    size_t used = 0;
    int written = snprintf(buf, cap, "[");
    used = written > 0 ? (size_t)written : 0;
    bool first = true;
    for (uint16_t i = 0; i < n && used + 1 < cap; i++) {
        if (rec[i].ssid[0] == 0) {
            continue;
        }
        int dup = 0;
        for (uint16_t j = 0; j < i; j++) {
            if (rec[j].ssid[0] != 0 && strcmp((const char *)rec[j].ssid,
                                              (const char *)rec[i].ssid) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        char ssid[2 * sizeof(rec[i].ssid) + 1];
        json_escape(ssid, sizeof(ssid), (const char *)rec[i].ssid);
        written = snprintf(buf + used, cap - used, "%s{\"ssid\":\"%s\",\"rssi\":%d}",
                           first ? "" : ",", ssid, rec[i].rssi);
        if (written <= 0 || (size_t)written >= cap - used) {
            break;
        }
        used += (size_t)written;
        first = false;
    }
    written = snprintf(buf + used, cap - used, "]");
    if (written > 0 && (size_t)written < cap - used) {
        used += (size_t)written;
    }
    return used;
}
