#include "config.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config";
static const char *NVS_NAMESPACE = "dongle";
static const char *KEY_SERVER = "server";
static const char *KEY_BUSID = "busid";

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
    nvs_close(h);

    ESP_LOGI(TAG, "server %s, device %s", cfg->server, cfg->busid);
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

unsigned config_generation(void) {
    return s_generation;
}
