#include "console.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"

#include "bridge.h"
#include "config.h"
#include "download.h"

#include <stdarg.h>

static const char *TAG = "console";

static bool s_running;
static bool s_task;
static dongle_config_t *s_cfg;

/* Logs go to the CDC console as well: once TinyUSB owns the port there is no
 * other way to read them, and debugging needs them more than the help text. */
static vprintf_like_t s_prev_log;

static int cdc_vprintf(const char *fmt, va_list ap) {
    char buf[200];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (s_running) {
        tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, (const uint8_t *)buf, strlen(buf));
        tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
    }
    if (s_prev_log != NULL) {
        s_prev_log(fmt, copy);
    }
    va_end(copy);
    return n;
}

static void write_str(const char *s) {
    tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, (const uint8_t *)s, strlen(s));
    tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
}

static void help(void) {
    write_str("\r\ncommands:\r\n"
              "  server <host>   farplug server address\r\n"
              "  device <busid>  device to attach, empty for the only one\r\n"
              "  status          what this dongle is set to\r\n"
              "  attach          present the device to this host\r\n"
              "  detach          take it away again, keep the session closed\r\n"
              "  download        reboot into the ROM bootloader, for flashing\r\n"
              "  help\r\n\r\n");
}

static void handle_line(char *line) {
    /* Trim the trailing newline and any spaces the terminal added. */
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == ' ')) {
        line[--n] = 0;
    }
    if (n == 0) {
        return;
    }

    char *arg = strchr(line, ' ');
    if (arg != NULL) {
        *arg++ = 0;
        while (*arg == ' ') {
            arg++;
        }
    }

    if (strcmp(line, "server") == 0 && arg != NULL) {
        strncpy(s_cfg->server, arg, sizeof(s_cfg->server) - 1);
        s_cfg->server[sizeof(s_cfg->server) - 1] = 0;
        write_str(config_save(s_cfg) ? "ok\r\n" : "could not save\r\n");
        return;
    }
    if (strcmp(line, "device") == 0) {
        strncpy(s_cfg->busid, arg != NULL ? arg : "", sizeof(s_cfg->busid) - 1);
        s_cfg->busid[sizeof(s_cfg->busid) - 1] = 0;
        write_str(config_save(s_cfg) ? "ok\r\n" : "could not save\r\n");
        return;
    }
    if (strcmp(line, "status") == 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "server %s\r\ndevice %s\r\n", s_cfg->server,
                 s_cfg->busid[0] != 0 ? s_cfg->busid : "(only one exported)");
        write_str(buf);
        return;
    }
    if (strcmp(line, "attach") == 0) {
        bridge_attach();
        write_str("attaching\r\n");
        return;
    }
    if (strcmp(line, "detach") == 0) {
        bridge_detach();
        write_str("detaching\r\n");
        return;
    }
    if (strcmp(line, "download") == 0) {
        write_str("entering download mode\r\n");
        vTaskDelay(pdMS_TO_TICKS(300));
        dongle_enter_download();
        return;
    }
    if (strcmp(line, "help") == 0) {
        help();
        return;
    }
    write_str("unknown command, try help\r\n");
}

static void console_task(void *arg) {
    (void)arg;
    char line[96];
    size_t used = 0;

    help();
    for (;;) {
        if (!s_running) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        uint8_t buf[32];
        size_t got = 0;
        if (tinyusb_cdcacm_read(TINYUSB_CDC_ACM_0, buf, sizeof(buf), &got) == ESP_OK && got > 0) {
            for (size_t i = 0; i < got; i++) {
                char c = (char)buf[i];
                if (c == '\r' || c == '\n') {
                    if (used > 0) {
                        line[used] = 0;
                        handle_line(line);
                        used = 0;
                    }
                } else if (used + 1 < sizeof(line)) {
                    line[used++] = c;
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

esp_err_t console_start(void) {
    if (s_running) {
        return ESP_OK;
    }
    /* Default descriptors: esp_tinyusb builds a CDC ACM device from Kconfig. */
    tinyusb_config_t cfg = TINYUSB_CONFIG_FULL_SPEED(NULL, NULL);
    esp_err_t err = tinyusb_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tinyusb_driver_install: %s", esp_err_to_name(err));
        return err;
    }
    tinyusb_config_cdcacm_t acm = {
        .cdc_port = TINYUSB_CDC_ACM_0,
    };
    err = tinyusb_cdcacm_init(&acm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tinyusb_cdcacm_init: %s", esp_err_to_name(err));
        tinyusb_driver_uninstall();
        return err;
    }
    s_running = true;
    if (s_prev_log == NULL) {
        s_prev_log = esp_log_set_vprintf(cdc_vprintf);
    }
    if (!s_task) {
        s_task = xTaskCreate(console_task, "console", 4096, NULL, 3, NULL) == pdPASS;
    }
    ESP_LOGI(TAG, "console ready over the USB port");
    return ESP_OK;
}

void console_stop(void) {
    if (!s_running) {
        return;
    }
    s_running = false;
    /* The ACM object outlives the driver: leaving it initialized makes the
     * next console_start fail with ESP_ERR_INVALID_STATE, which is exactly
     * when the console is needed most (after a detach). */
    tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_0);
    tinyusb_driver_uninstall();
    ESP_LOGI(TAG, "console released for the gadget");
}

bool console_running(void) {
    return s_running;
}

void console_bind(dongle_config_t *cfg) {
    s_cfg = cfg;
}
