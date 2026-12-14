#include "config.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config";
static const char *NVS_NAMESPACE = "dongle";
static const char *KEY_SERVER = "server";
static const char *KEY_BUSID = "busid";
static const char *KEY_SSID = "ssid";
static const char *KEY_PASS = "pass";
static const char *KEY_LED = "led";

static unsigned s_generation;

static void copy_out(char *dst, size_t cap, const char *src) {
    if (src == NULL) {
        dst[0] = 0;
        return;
    }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = 0;
}

void config_load(dongle_config_t *cfg) {
    copy_out(cfg->server, sizeof(cfg->server), CONFIG_DONGLE_SERVER);
    copy_out(cfg->busid, sizeof(cfg->busid), CONFIG_DONGLE_BUSID);
    copy_out(cfg->ssid, sizeof(cfg->ssid), CONFIG_DONGLE_WIFI_SSID);
    copy_out(cfg->pass, sizeof(cfg->pass), CONFIG_DONGLE_WIFI_PASSWORD);
    cfg->led = CONFIG_DONGLE_LED_BRIGHTNESS;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(cfg->server);
    if (nvs_get_str(h, KEY_SERVER, cfg->server, &len) != ESP_OK) {
        copy_out(cfg->server, sizeof(cfg->server), CONFIG_DONGLE_SERVER);
    }
    len = sizeof(cfg->busid);
    if (nvs_get_str(h, KEY_BUSID, cfg->busid, &len) != ESP_OK) {
        copy_out(cfg->busid, sizeof(cfg->busid), CONFIG_DONGLE_BUSID);
    }
    len = sizeof(cfg->ssid);
    if (nvs_get_str(h, KEY_SSID, cfg->ssid, &len) != ESP_OK) {
        copy_out(cfg->ssid, sizeof(cfg->ssid), CONFIG_DONGLE_WIFI_SSID);
    }
    len = sizeof(cfg->pass);
    if (nvs_get_str(h, KEY_PASS, cfg->pass, &len) != ESP_OK) {
        copy_out(cfg->pass, sizeof(cfg->pass), CONFIG_DONGLE_WIFI_PASSWORD);
    }
    if (nvs_get_u8(h, KEY_LED, &cfg->led) != ESP_OK) {
        cfg->led = CONFIG_DONGLE_LED_BRIGHTNESS;
    }
    nvs_close(h);

    ESP_LOGI(TAG, "server %s, device %s, wifi %s", cfg->server, cfg->busid,
             cfg->ssid[0] != 0 ? cfg->ssid : "(unset)");
}

bool config_save(const dongle_config_t *cfg) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open: %s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_str(h, KEY_SERVER, cfg->server);
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_BUSID, cfg->busid);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(h, KEY_LED, cfg->led);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving: %s", esp_err_to_name(err));
        return false;
    }
    s_generation++;
    ESP_LOGI(TAG, "saved: server %s, device %s", cfg->server, cfg->busid);
    return true;
}

bool config_save_wifi(dongle_config_t *cfg, const char *ssid, const char *pass) {
    if (ssid == NULL || ssid[0] == 0) {
        return false;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open: %s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_str(h, KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_PASS, pass != NULL ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving wifi: %s", esp_err_to_name(err));
        return false;
    }
    copy_out(cfg->ssid, sizeof(cfg->ssid), ssid);
    copy_out(cfg->pass, sizeof(cfg->pass), pass != NULL ? pass : "");
    s_generation++;
    ESP_LOGI(TAG, "saved wifi %s", cfg->ssid);
    return true;
}

bool config_forget_wifi(dongle_config_t *cfg) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return false;
    }
    esp_err_t e1 = nvs_erase_key(h, KEY_SSID);
    esp_err_t e2 = nvs_erase_key(h, KEY_PASS);
    if (e1 == ESP_OK && e2 == ESP_OK) {
        err = nvs_commit(h);
    } else if (e1 != ESP_OK && e1 != ESP_ERR_NVS_NOT_FOUND) {
        err = e1;
    } else if (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) {
        err = e2;
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "forgetting wifi: %s", esp_err_to_name(err));
        return false;
    }
    cfg->ssid[0] = 0;
    cfg->pass[0] = 0;
    s_generation++;
    ESP_LOGI(TAG, "wifi forgotten");
    return true;
}

unsigned config_generation(void) {
    return s_generation;
}
