#include "net.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "session.h"
#include "usbdev.h"

static const char *TAG = "net";

#define GOT_IP BIT0

static EventGroupHandle_t s_wifi_events;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi dropped, reconnecting");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, GOT_IP);
    }
}

esp_err_t wifi_connect(void) {
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));

    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid, CONFIG_FARPLUG_WIFI_SSID, sizeof(wc.sta.ssid));
    strncpy((char *)wc.sta.password, CONFIG_FARPLUG_WIFI_PASSWORD, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_connect());

    /* Wait forever: without an address the server is unreachable anyway, and
     * giving up would just leave a device that has to be power cycled. */
    xEventGroupWaitBits(s_wifi_events, GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip) == ESP_OK) {
        ESP_LOGI(TAG, "got address " IPSTR, IP2STR(&ip.ip));
    }
    return ESP_OK;
}

/* Announce the same service the Linux server does, so `farplug discover` and
 * the client's mDNS lookup find the board without being told an address. */
static void advertise(int port) {
    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);

    char instance[32];
    snprintf(instance, sizeof(instance), "farplug-%02x%02x%02x", mac[3], mac[4], mac[5]);

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_init: %s", esp_err_to_name(err));
        return;
    }
    mdns_hostname_set(instance);

    static mdns_txt_item_t txt[] = {{"version", "esp32"}};
    err = mdns_service_add(NULL, "_farplug", "_tcp", (uint16_t)port, txt, 1);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_service_add: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "announced as %s.local", instance);
}

static int sock_read_full(void *ctx, void *buf, size_t len) {
    int fd = *(int *)ctx;
    uint8_t *p = buf;
    while (len > 0) {
        int n = recv(fd, p, len, 0);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int sock_write_full(void *ctx, const void *buf, size_t len) {
    int fd = *(int *)ctx;
    const uint8_t *p = buf;
    while (len > 0) {
        int n = send(fd, p, len, 0);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

typedef struct {
    int fd; /* first: the read and write hooks take the context as an int */
    SemaphoreHandle_t write_lock;
} conn_t;

static void conn_lock(void *ctx) {
    xSemaphoreTake(((conn_t *)ctx)->write_lock, portMAX_DELAY);
}

static void conn_unlock(void *ctx) {
    xSemaphoreGive(((conn_t *)ctx)->write_lock);
}

/* Unblocks the session's read when the device is unplugged. */
static void conn_shutdown(void *ctx) {
    shutdown(((conn_t *)ctx)->fd, SHUT_RDWR);
}

static void session_task(void *arg) {
    conn_t conn = {.fd = (int)(intptr_t)arg, .write_lock = xSemaphoreCreateMutex()};

    int one = 1;
    setsockopt(conn.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    usbip_session_t *session = calloc(1, sizeof(*session));
    if (session != NULL && conn.write_lock != NULL) {
        *session = (usbip_session_t){
            .io = {.read_full = sock_read_full,
                   .write_full = sock_write_full,
                   .lock = conn_lock,
                   .unlock = conn_unlock,
                   .shutdown = conn_shutdown,
                   .ctx = &conn},
            .backend = usbdev_backend(),
            .backend_ctx = NULL,
            .busid = "usb",
            .scratch = usbdev_scratch(),
            .max_transfer = usbdev_scratch_size(),
        };
        usbip_serve(session);
    }

    shutdown(conn.fd, SHUT_RDWR);
    close(conn.fd);
    free(session);
    if (conn.write_lock != NULL) {
        vSemaphoreDelete(conn.write_lock);
    }
    vTaskDelete(NULL);
}

void net_start(int port) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        ESP_LOGE(TAG, "socket: %d", errno);
        return;
    }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind: %d", errno);
        return;
    }
    if (listen(lfd, 2) < 0) {
        ESP_LOGE(TAG, "listen: %d", errno);
        return;
    }

    advertise(port);

    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            ESP_LOGW(TAG, "accept: %d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        ESP_LOGI(TAG, "client connected");
        /* One task per connection: a client may list devices while another
         * is attached, and the backend refuses a second import. */
        xTaskCreate(session_task, "usbip", 8192, (void *)(intptr_t)fd, 5, NULL);
    }
}
