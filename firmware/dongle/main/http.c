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

/* Removes the mirrored device from this host. */
static esp_err_t detach_handler(httpd_req_t *req) {
    bridge_detach();
    return httpd_resp_sendstr(req, "detaching\n");
}

/* A page for the same three things, for when curl is not at hand. It holds no
 * state of its own: everything it shows comes from /status, and every button
 * is one of the endpoints above. */
static const char s_page[] =
    "<!doctype html>\n"
    "<html lang=en>\n"
    "<meta charset=utf-8>\n"
    "<meta name=viewport content='width=device-width,initial-scale=1'>\n"
    "<title>farplug dongle</title>\n"
    "<style>\n"
    "body{font:15px/1.5 system-ui,sans-serif;margin:0;padding:24px;background:#141414;color:#e9e9e9}\n"
    "main{max-width:34rem;margin:0 auto}\n"
    "h1{font-size:1.05rem;font-weight:600;margin:0 0 6px;letter-spacing:.02em}\n"
    "p{margin:0 0 18px;font-size:.85rem;opacity:.75}\n"
    "label{display:block;margin:14px 0 4px;font-size:.78rem;opacity:.6;text-transform:uppercase;letter-spacing:.06em}\n"
    "input{box-sizing:border-box;width:100%;padding:9px 10px;background:#1d1d1d;border:1px solid #333;border-radius:7px;color:inherit;font:inherit}\n"
    "button{padding:9px 16px;margin:0 8px 0 0;border:1px solid #3a3a3a;border-radius:7px;background:#242424;color:inherit;font:inherit;cursor:pointer}\n"
    "button:hover{background:#303030}\n"
    ".row{margin-top:18px}\n"
    "pre{margin:22px 0 0;padding:12px;background:#1a1a1a;border:1px solid #2b2b2b;border-radius:7px;font:12px/1.45 ui-monospace,monospace;white-space:pre-wrap;max-height:20rem;overflow:auto;color:#bfbfbf}\n"
    "</style>\n"
    "<main>\n"
    "<h1>farplug dongle</h1>\n"
    "<p id=state>loading</p>\n"
    "<form id=cfg>\n"
    "<label for=server>server</label>\n"
    "<input id=server name=server placeholder=farplug.local autocomplete=off spellcheck=false>\n"
    "<label for=device>device</label>\n"
    "<input id=device name=device placeholder='empty = the only one exported' autocomplete=off spellcheck=false>\n"
    "<div class=row>\n"
    "<button type=submit>save</button>\n"
    "<button type=button id=go>attach</button>\n"
    "<button type=button id=stop>detach</button>\n"
    "</div>\n"
    "</form>\n"
    "<pre id=log></pre>\n"
    "<script>\n"
    "const q=id=>document.getElementById(id);\n"
    "async function show(){\n"
    "  const s=await (await fetch('/status')).json();\n"
    "  q('server').value=s.server; q('device').value=s.busid;\n"
    "  q('state').textContent=s.attached?'attached: '+s.busid+' is presented to this host'"
    ": (s.busid?'detached: nothing is presented':'no device selected');\n"
    "}\n"
    "q('cfg').onsubmit=async e=>{\n"
    "  e.preventDefault();\n"
    "  q('state').textContent='saving';\n"
    "  await fetch('/config',{method:'POST',"
    "headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:new URLSearchParams(new FormData(e.target)).toString()});\n"
    "  setTimeout(show,1500);\n"
    "};\n"
    "q('go').onclick=()=>{fetch('/attach');setTimeout(show,2500);};\n"
    "q('stop').onclick=()=>{fetch('/detach');setTimeout(show,800);};\n"
    "fetch('/log').then(r=>r.text()).then(t=>{q('log').textContent=t;});\n"
    "show();\n"
    "</script>\n"
    "</main>\n";

static esp_err_t page_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, s_page);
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
    httpd_uri_t detach = {
        .uri = "/detach",
        .method = HTTP_GET,
        .handler = detach_handler,
    };
    httpd_uri_t page = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = page_handler,
    };
    httpd_register_uri_handler(server, &status);
    httpd_register_uri_handler(server, &setconfig);
    httpd_register_uri_handler(server, &getlog);
    httpd_register_uri_handler(server, &attach);
    httpd_register_uri_handler(server, &detach);
    httpd_register_uri_handler(server, &page);
    ESP_LOGI(TAG, "control API on port %d", config.server_port);
    return ESP_OK;
}
