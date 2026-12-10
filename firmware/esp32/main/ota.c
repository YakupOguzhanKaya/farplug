#include "ota.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ota";

static void restart_task(void *arg) {
    (void)arg;
    /* Let the reply reach the client before the socket dies with the board. */
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static esp_err_t version_handler(httpd_req_t *req) {
    const esp_app_desc_t *app = esp_app_get_description();
    char body[160];
    int n = snprintf(body, sizeof(body), "{\"name\":\"%s\",\"version\":\"%s\"}\n", app->project_name,
                     app->version);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

static esp_err_t update_handler(httpd_req_t *req) {
    if (req->content_len <= 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "need a firmware image in the body\n");
    }

    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (slot == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "no OTA slot\n");
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(slot, OTA_SIZE_UNKNOWN, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "could not start the update\n");
    }

    uint8_t buf[1024];
    size_t remaining = req->content_len;
    while (remaining > 0) {
        int want = remaining < sizeof(buf) ? (int)remaining : (int)sizeof(buf);
        int got = httpd_req_recv(req, (char *)buf, want);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (got <= 0) {
            esp_ota_abort(handle);
            ESP_LOGW(TAG, "body ended early, update abandoned");
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "body ended early\n");
        }
        err = esp_ota_write(handle, buf, (size_t)got);
        if (err != ESP_OK) {
            esp_ota_abort(handle);
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "write failed\n");
        }
        remaining -= (size_t)got;
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "image rejected\n");
    }
    err = esp_ota_set_boot_partition(slot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s", esp_err_to_name(err));
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "could not switch boot slot\n");
    }

    ESP_LOGI(TAG, "%u bytes written to %s, restarting", (unsigned)req->content_len, slot->label);
    httpd_resp_sendstr(req, "ok, restarting\n");
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

esp_err_t ota_start(int port) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = (uint16_t)port;
    config.lru_purge_enable = true;
    /* A firmware image arrives in one long request. */
    config.recv_wait_timeout = 30;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }
    httpd_uri_t version = {.uri = "/version", .method = HTTP_GET, .handler = version_handler};
    httpd_uri_t update = {.uri = "/update", .method = HTTP_POST, .handler = update_handler};
    httpd_register_uri_handler(server, &version);
    httpd_register_uri_handler(server, &update);
    ESP_LOGI(TAG, "OTA on port %d", port);
    return ESP_OK;
}
