#include "http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bridge.h"
#include "download.h"
#include "led.h"
#include "logring.h"
#include "wifi.h"

static const char *TAG = "http";
static dongle_config_t *s_cfg;
static volatile bool s_attached;
static volatile bool s_setup;

void http_set_attached(bool attached) {
    s_attached = attached;
}

void http_set_setup(bool setup) {
    s_setup = setup;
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
        return true; /* present, even when empty: the caller may be clearing it */
    }
    return false;
}

/* Reads `k=v&k=v` from the query string and then from a form body. */
static size_t read_params(httpd_req_t *req, char *params, size_t cap) {
    size_t used = 0;
    char query[192];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        used = strlen(query);
        if (used > cap - 1) {
            used = cap - 1;
        }
        memcpy(params, query, used);
        params[used] = 0;
    }
    if (req->content_len > 0 && req->content_len < cap - used - 1) {
        if (used > 0) {
            params[used++] = '&';
        }
        int got = httpd_req_recv(req, params + used, req->content_len);
        if (got > 0) {
            params[used + (size_t)got] = 0;
            used += (size_t)got;
        }
    }
    params[used] = 0;
    return used;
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

/* Runs after the reply has gone out: the gadget or the network is about to be
 * rebuilt, and the browser would otherwise see the connection die mid-response. */
static uint32_t s_reboot_delay_ms = 1200;

static void reboot_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(s_reboot_delay_ms));
    esp_restart();
    vTaskDelete(NULL);
}

static void schedule_reboot(uint32_t delay_ms) {
    s_reboot_delay_ms = delay_ms;
    xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL);
}

static esp_err_t status_handler(httpd_req_t *req) {
    char ssid[2 * DONGLE_SSID_LEN + 1];
    json_escape(ssid, sizeof(ssid), s_cfg->ssid);
    char body[400];
    int n = snprintf(body, sizeof(body),
                     "{\"server\":\"%s\",\"busid\":\"%s\",\"ssid\":\"%s\","
                     "\"setup\":%s,\"attached\":%s,\"led\":%u}\n",
                     s_cfg->server, s_cfg->busid, ssid, s_setup ? "true" : "false",
                     s_attached ? "true" : "false", (unsigned)s_cfg->led);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

static esp_err_t config_handler(httpd_req_t *req) {
    char params[256];
    read_params(req, params, sizeof(params));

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
    if (param(params, "led", value, sizeof(value))) {
        int pct = atoi(value);
        next.led = pct < 0 ? 0 : (pct > 100 ? 100 : (uint8_t)pct);
        changed = true;
    }

    if (!changed) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "need server=, device= and/or led=\n");
    }

    if (!config_save(&next)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "could not save\n");
    }
    *s_cfg = next;
    led_brightness(s_cfg->led);

    char body[160];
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

/* Presenting a device needs a server to reach, and in setup mode there is no
 * network at all: the bridge task has not even started. Saying so beats
 * setting a flag nobody reads. */
static esp_err_t no_setup(httpd_req_t *req) {
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, "save wifi first: attach needs the network\n");
}

/* Presents the mirrored device to this host. */
static esp_err_t attach_handler(httpd_req_t *req) {
    if (s_setup) {
        return no_setup(req);
    }
    bridge_attach();
    return httpd_resp_sendstr(req, "attaching\n");
}

/* Removes the mirrored device from this host. */
static esp_err_t detach_handler(httpd_req_t *req) {
    if (s_setup) {
        return no_setup(req);
    }
    bridge_detach();
    return httpd_resp_sendstr(req, "detaching\n");
}

/* Nearby networks, so the setup page can offer them instead of a text field. */
static esp_err_t scan_handler(httpd_req_t *req) {
    static char buf[900];
    size_t n = wifi_scan_json(buf, sizeof(buf));
    if (n == 0) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "[]\n");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

/* Saves Wi-Fi credentials, joins the network while the page is still reachable,
 * and reports the address the board got: over USB that address is the one
 * thing the host cannot find out any other way. Then it restarts, because the
 * network stack, the netif and the gadget are all built around the credentials
 * and the USB port has to go back to the mirrored device. */
static esp_err_t wifi_handler(httpd_req_t *req) {
    char params[320];
    read_params(req, params, sizeof(params));

    char ssid[DONGLE_SSID_LEN];
    char pass[DONGLE_PASS_LEN];
    if (!param(params, "ssid", ssid, sizeof(ssid))) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "need ssid=\n");
    }
    if (!param(params, "pass", pass, sizeof(pass))) {
        pass[0] = 0;
    }
    if (!config_save_wifi(s_cfg, ssid, pass)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "could not save\n");
    }

    led_state(DONGLE_LED_CONNECTING);
    bool joined = wifi_connect(ssid, pass, 25000) == ESP_OK;
    led_state(DONGLE_LED_SETUP);
    char ip[20] = "";
    if (joined) {
        esp_netif_ip_info_t info;
        if (esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &info) ==
            ESP_OK) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
        }
    }

    char body[200];
    int n = snprintf(body, sizeof(body),
                     "{\"joined\":%s,\"ssid\":\"%s\",\"ip\":\"%s\"}\n",
                     joined ? "true" : "false", ssid, ip);
    if (joined) {
        /* Long enough to read the address, short enough that the device comes
         * back on this host without being touched. */
        schedule_reboot(8000);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

/* Back to setup mode: the board comes up as a USB network adapter again. */
static esp_err_t forget_handler(httpd_req_t *req) {
    if (!config_forget_wifi(s_cfg)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "could not erase\n");
    }
    schedule_reboot(1200);
    return httpd_resp_sendstr(req, "wifi forgotten; rebooting into setup\n");
}

/* Turns off anything that could be an addressable LED on this board, one
 * candidate pin at a time: the point is to find out which pin the light is
 * actually on, by making it go dark. */
static const int k_led_pins[] = {21, 48, 47, 38, 18, 17, 16, 15, 14, 13, 12, 11,
                                 10, 9,  8,  7,  6,  5,  4,  2,  39, 40, 41, 42};

static esp_err_t blackout_handler(httpd_req_t *req) {
    int tried = 0;
    for (size_t i = 0; i < sizeof(k_led_pins) / sizeof(k_led_pins[0]); i++) {
        if (led_send(k_led_pins[i], 0, 0, 0)) {
            tried++;
        }
    }
    char body[64];
    int n = snprintf(body, sizeof(body), "black sent to %d pins\n", tried);
    return httpd_resp_send(req, body, n);
}

/* One frame to one pin: GET /led?gpio=21&rgb=ff8000 */
static esp_err_t led_handler(httpd_req_t *req) {
    char params[128];
    read_params(req, params, sizeof(params));
    char value[32];
    int gpio = -1;
    if (param(params, "gpio", value, sizeof(value))) {
        gpio = atoi(value);
    }
    uint8_t r = 0, g = 0, b = 0;
    if (param(params, "rgb", value, sizeof(value))) {
        unsigned long hex = strtoul(value, NULL, 16);
        r = (uint8_t)(hex >> 16);
        g = (uint8_t)(hex >> 8);
        b = (uint8_t)hex;
    }
    if (gpio < 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "gpio=N?\n");
    }
    if (!led_send(gpio, r, g, b)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "could not drive that pin\n");
    }
    return httpd_resp_sendstr(req, "sent\n");
}

/* Reboots into the ROM bootloader so a flash needs no button presses. */
static esp_err_t download_handler(httpd_req_t *req) {
    httpd_resp_sendstr(req, "entering download mode\n");
    /* The reply has to be on the wire before the chip stops running. */
    vTaskDelay(pdMS_TO_TICKS(300));
    dongle_enter_download();
    return ESP_OK;
}

/* A page for the same things, for when curl is not at hand. It holds no state
 * of its own: everything it shows comes from /status, and every button is one
 * of the endpoints above. */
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
    "h2{font-size:.8rem;font-weight:600;margin:26px 0 4px;opacity:.55;text-transform:uppercase;letter-spacing:.08em}\n"
    "p{margin:0 0 14px;font-size:.85rem;opacity:.75}\n"
    "label{display:block;margin:12px 0 4px;font-size:.75rem;opacity:.6;text-transform:uppercase;letter-spacing:.06em}\n"
    "input,select{box-sizing:border-box;width:100%;padding:9px 10px;background:#1d1d1d;border:1px solid #333;border-radius:7px;color:inherit;font:inherit}\n"
    "select{padding:8px 10px}\n"
    "button{padding:9px 16px;margin:0 8px 8px 0;border:1px solid #3a3a3a;border-radius:7px;background:#242424;color:inherit;font:inherit;cursor:pointer}\n"
    "button:hover{background:#303030}\n"
    ".row{margin-top:14px}\n"
    "pre{margin:24px 0 0;padding:12px;background:#1a1a1a;border:1px solid #2b2b2b;border-radius:7px;font:12px/1.45 ui-monospace,monospace;white-space:pre-wrap;max-height:20rem;overflow:auto;color:#bfbfbf}\n"
    "</style>\n"
    "<main>\n"
    "<h1>farplug dongle</h1>\n"
    "<p id=state>loading</p>\n"
    "<h2>wifi</h2>\n"
    "<form id=wifi>\n"
    "<label for=net>network</label>\n"
    "<select id=net name=ssid></select>\n"
    "<label for=pass>password</label>\n"
    "<input id=pass name=pass type=password autocomplete=off placeholder='leave empty for an open network'>\n"
    "<div class=row><button type=button id=scan>scan</button><button type=submit>save wifi</button><button type=button id=forget>forget</button></div>\n"
    "</form>\n"
    "<h2>device</h2>\n"
    "<form id=cfg>\n"
    "<label for=server>server</label>\n"
    "<input id=server name=server placeholder=farplug.local autocomplete=off spellcheck=false>\n"
    "<label for=device>device</label>\n"
    "<input id=device name=device placeholder='empty = the only one exported' autocomplete=off spellcheck=false>\n"
    "<label for=led>status led brightness (%)</label>\n"
    "<input id=led name=led type=number min=0 max=100 step=5>\n"
    "<div class=row><button type=submit>save</button><button type=button id=go>attach</button><button type=button id=stop>detach</button><button type=button id=clear>clear</button><button type=button id=flash>flash mode</button></div>\n"
    "</form>\n"
    "<pre id=log></pre>\n"
    "<script>\n"
    "const q=id=>document.getElementById(id);\n"
    "function post(url,body){return fetch(url,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});}\n"
    "async function scan(){\n"
    "  const box=q('net');\n"
    "  box.innerHTML='<option>scanning</option>';\n"
    "  try{ var list=await (await fetch('/scan')).json(); }catch(e){ list=[]; }\n"
    "  box.innerHTML='';\n"
    "  if(!list.length){ box.innerHTML=''; const o=document.createElement('option'); o.value=q('net').dataset.cur; o.textContent=q('net').dataset.cur||'no networks'; box.appendChild(o); return; }\n"
    "  for(const n of list){ const o=document.createElement('option'); o.value=n.ssid; o.textContent=n.ssid+'  '+n.rssi+' dBm'; box.appendChild(o); }\n"
    "}\n"
    "async function show(){\n"
    "  const s=await (await fetch('/status')).json();\n"
    "  q('server').value=s.server; q('device').value=s.busid; q('led').value=s.led;\n"
    "  q('net').dataset.cur=s.ssid;\n"
    "  if(!q('net').options.length || q('net').selectedIndex<0){ q('net').innerHTML='<option>'+s.ssid+'</option>'; q('net').value=s.ssid; }\n"
    "  const none=!s.server;\n"
    "  q('go').hidden=q('stop').hidden=q('clear').hidden=none||s.setup;\n"
    "  q('go').disabled=q('stop').disabled=s.setup;\n"
    "  q('state').textContent=s.setup\n"
    "    ? (s.ssid?'joined '+s.ssid+'; not attached yet':'setup mode: pick a wifi network below')\n"
    "    : !s.server ? 'nothing configured: set a server below'\n"
    "    : (s.attached?'attached: '+(s.busid||'the only device')+' is presented to this host'\n"
    "    : 'detached: on '+s.ssid);\n"
    "}\n"
    "q('scan').onclick=scan;\n"
    "q('wifi').onsubmit=async e=>{\n"
    "  e.preventDefault();\n"
    "  q('state').textContent='joining '+q('net').value+', up to 25 seconds';\n"
    "  let r=null;\n"
    "  try{ r=await (await post('/wifi',new URLSearchParams(new FormData(e.target)).toString())).json(); }catch(err){}\n"
    "  q('state').textContent = r&&r.joined\n"
    "    ? 'joined '+r.ssid+'. address: '+r.ip+' -- this page restarts in a few seconds'\n"
    "    : 'could not join. check the password and the network, then try again';\n"
    "};\n"
    "q('forget').onclick=async()=>{q('state').textContent='wifi forgotten, the board will restart in setup mode';await post('/wifi-forget','');};\n"
    "q('cfg').onsubmit=async e=>{e.preventDefault();q('state').textContent='saving';await post('/config',new URLSearchParams(new FormData(e.target)).toString());setTimeout(show,1500);};\n"
    "q('go').onclick=()=>{fetch('/attach').then(r=>{if(!r.ok)q('state').textContent='save wifi first: attach needs the network'});setTimeout(show,2500);};\n"
    "q('stop').onclick=()=>{fetch('/detach');setTimeout(show,800);};\n"
    "q('clear').onclick=async()=>{q('state').textContent='clearing';await post('/config','server=&device=');setTimeout(show,2000);};\n"
    "q('flash').onclick=()=>{if(confirm('reboot into the ROM bootloader, for flashing over USB?')){q('state').textContent='restarting into download mode';post('/download','');}};\n"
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
    config.max_uri_handlers = 14;
    /* The device form copies the whole config struct onto the stack, and the
     * Wi-Fi handler joins a network from here; 4 KB overflowed (coredump). */
    config.stack_size = 8192;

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
    httpd_uri_t detach = {
        .uri = "/detach",
        .method = HTTP_GET,
        .handler = detach_handler,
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
    httpd_uri_t scan = {
        .uri = "/scan",
        .method = HTTP_GET,
        .handler = scan_handler,
    };
    httpd_uri_t setwifi = {
        .uri = "/wifi",
        .method = HTTP_POST,
        .handler = wifi_handler,
    };
    httpd_uri_t forget = {
        .uri = "/wifi-forget",
        .method = HTTP_POST,
        .handler = forget_handler,
    };
    httpd_uri_t led = {
        .uri = "/led",
        .method = HTTP_GET,
        .handler = led_handler,
    };
    httpd_uri_t blackout = {
        .uri = "/blackout",
        .method = HTTP_GET,
        .handler = blackout_handler,
    };
    httpd_uri_t download = {
        .uri = "/download",
        .method = HTTP_POST,
        .handler = download_handler,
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
    httpd_register_uri_handler(server, &scan);
    httpd_register_uri_handler(server, &setwifi);
    httpd_register_uri_handler(server, &forget);
    httpd_register_uri_handler(server, &led);
    httpd_register_uri_handler(server, &blackout);
    httpd_register_uri_handler(server, &download);
    httpd_register_uri_handler(server, &page);
    ESP_LOGI(TAG, "control API on port %d", config.server_port);
    return ESP_OK;
}
