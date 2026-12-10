#include "gadget.h"

#include <string.h>

#include "esp_log.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"

static const char *TAG = "gadget";

#define DESCRIPTOR_MAX 256
#define STRING_MAX 40

static uint8_t s_device[18];
static size_t s_device_len;
static uint8_t s_config[DESCRIPTOR_MAX];
static size_t s_config_len;
static char s_strings[3][STRING_MAX];
static const char *s_string_ptrs[3];
static bool s_installed;

esp_err_t gadget_store_descriptors(const uint8_t *device, size_t device_len,
                                   const uint8_t *config, size_t config_len,
                                   const char *manufacturer, const char *product,
                                   const char *serial) {
    if (device_len < sizeof(s_device) || config_len == 0 ||
        config_len > sizeof(s_config)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(s_device, device, sizeof(s_device));
    s_device_len = sizeof(s_device);
    memcpy(s_config, config, config_len);
    s_config_len = config_len;

    strncpy(s_strings[0], manufacturer != NULL ? manufacturer : "", STRING_MAX - 1);
    strncpy(s_strings[1], product != NULL ? product : "", STRING_MAX - 1);
    strncpy(s_strings[2], serial != NULL ? serial : "", STRING_MAX - 1);
    for (int i = 0; i < 3; i++) {
        s_string_ptrs[i] = s_strings[i];
    }

    /* The cloned device descriptor keeps the remote indices for the strings it
     * has; a device that reports none must not be asked for them. */
    ESP_LOGI(TAG, "descriptors stored: %04x:%04x, %zu bytes of configuration",
             s_device[8] | (s_device[9] << 8), s_device[10] | (s_device[11] << 8),
             s_config_len);
    return ESP_OK;
}

esp_err_t gadget_install(void) {
    if (s_device_len == 0 || s_config_len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_installed) {
        return ESP_OK;
    }

    tinyusb_config_t cfg = TINYUSB_CONFIG_FULL_SPEED(NULL, NULL);
    cfg.descriptor.device = (const tusb_desc_device_t *)s_device;
    cfg.descriptor.full_speed_config = s_config;
    cfg.descriptor.string = s_string_ptrs;
    cfg.descriptor.string_count = 3;

    esp_err_t err = tinyusb_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install: %s", esp_err_to_name(err));
        return err;
    }
    s_installed = true;
    ESP_LOGI(TAG, "enumerating to the host");
    return ESP_OK;
}

void gadget_uninstall(void) {
    if (!s_installed) {
        return;
    }
    tinyusb_driver_uninstall();
    s_installed = false;
    ESP_LOGI(TAG, "gadget removed from the host");
}
