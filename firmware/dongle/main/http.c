#include "http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "bridge.h"
#include "logring.h"

static const char *TAG = "http";
static dongle_config_t *s_cfg;
static volatile bool s_attached;

void http_set_attached(bool attached) {
    s_attached = attached;
}

/* Copies the value of `key` out of a `k=v&k=v` string, or returns false. */
static bool param(const char *src, const char *key, char *dst, size_t cap) {
    size_t klen = strlen(key);
    const char *p = src;
    while ((p = strstr(p, key)) != NULL) {
        /* Only match at a parameter boundary. */
        if (p != src && p[-1] != '&' && p[-1] != '?') {
            p += klen;
            continue;
        }
        p += klen;
        if (*p != '=') {
            continue;
        }
        p++;
        size_t n = 0;
        while (*p != 0 && *p != '&' && n + 1 < cap) {
            dst[n++] = *p++;
        }
        dst[n] = 0;
        return n > 0;
    }
    return false;
}

static esp_err_t status_handler(httpd_req_t *req) {
    char body[200];
    int n = snprintf(body, sizeof(body),
                     "{\"server\":\"%s\",\"busid\":\"%s\",\"attached\":%s}\n",
                     s_cfg->server, s_cfg->busid, s_attached ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

static esp_err_t config_handler(httpd_req_t *req) {
    /* Accept the parameters either in the query string or in a form body. */
    char params[320] = {0};
    size_t used = 0;

    char query[160];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        used = strlen(query);
        memcpy(params, query, used);
    }
    if (req->content_len > 0 && req->content_len < sizeof(params) - used - 1) {
        if (used > 0) {
            params[used++] = '&';
        }
        int got = httpd_req_recv(req, params + used, req->content_len);
        if (got > 0) {
            params[used + (size_t)got] = 0;
        }
    }

    dongle_config_t next = *s_cfg;
    bool changed = false;
    char value[DONGLE_SERVER_LEN];

    if (param(params, "server", value, sizeof(value))) {
        strncpy(next.server, value, sizeof(next.server) - 1);
        next.server[sizeof(next.server) - 1] = 0;
        changed = true;
    }
    if (param(params, "device", value, sizeof(next.busid)) ||
        param(params, "busid", value, sizeof(next.busid))) {
        strncpy(next.busid, value, sizeof(next.busid) - 1);
        next.busid[sizeof(next.busid) - 1] = 0;
        changed = true;
    }

    if (!changed) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "need server= and/or device=\n");
    }

    if (!config_save(&next)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "could not save\n");
    }
    *s_cfg = next;

    char body[200];
    int n = snprintf(body, sizeof(body), "{\"server\":\"%s\",\"busid\":\"%s\"}\n",
                     s_cfg->server, s_cfg->busid);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

/* What the firmware has been saying, since there may be no other channel. */
static esp_err_t log_handler(httpd_req_t *req) {
    static char buf[2048];
    size_t n = logring_take(buf, sizeof(buf));
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, buf, n);
}

/* Presents the mirrored device to this host. */
static esp_err_t attach_handler(httpd_req_t *req) {
    bridge_attach();
    return httpd_resp_sendstr(req, "attaching\n");
}

esp_err_t http_start(dongle_config_t *cfg) {
    s_cfg = cfg;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    /* The default asks for more sockets than lwIP has left after the HTTP
     * server's own internal ones, and httpd refuses to start at all. */
    config.max_open_sockets = 4;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }

    httpd_uri_t status = {
        .uri = "/status",
        .method = HTTP_GET,
        .handler = status_handler,
    };
    httpd_uri_t attach = {
        .uri = "/attach",
        .method = HTTP_GET,
        .handler = attach_handler,
    };
    httpd_uri_t getlog = {
        .uri = "/log",
        .method = HTTP_GET,
        .handler = log_handler,
    };
    httpd_uri_t setconfig = {
        .uri = "/config",
        .method = HTTP_POST,
        .handler = config_handler,
    };
    httpd_register_uri_handler(server, &status);
    httpd_register_uri_handler(server, &setconfig);
    httpd_register_uri_handler(server, &getlog);
    httpd_register_uri_handler(server, &attach);
    ESP_LOGI(TAG, "control API on port %d", config.server_port);
    return ESP_OK;
}
