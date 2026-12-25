#include "bridge.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "client.h"
#include "descriptors.h"
#include "console.h"
#include "gadget.h"
#include "led.h"
#include "http.h"
#include "usbip_proto.h"

static const char *TAG = "bridge";

#define DESCRIPTOR_MAX 256

/* One session at a time, so the mirror the gadget drives can live here. */
static usbip_mirror_t s_mirror;
static uint8_t s_mirror_buf[1024]; /* one IN URB, see IN_CHUNK in gadget.c */

/* URBs are submitted from the gadget's worker and from the TinyUSB task, and
 * the reader updates the pending table; all of it under this lock. */
static SemaphoreHandle_t s_io_lock;
static SemaphoreHandle_t s_reader_done;
static volatile bool s_link_dead;

/* The console and the gadget are the same USB port, so attaching hides the
 * very logs that would explain a failed attach. Setting this to 1 makes the
 * bridge stop after reading the descriptors and wait for someone to ask for
 * the device (console command `attach`, or GET /attach on the control API);
 * that is how a gadget problem is debugged. Normal use attaches at once. */
#define HOLD_ATTACH 0

static volatile bool s_attach_wanted;
static volatile bool s_detach_wanted;

void bridge_attach(void) {
    s_detach_wanted = false;
    s_attach_wanted = true;
}

void bridge_detach(void) {
    s_attach_wanted = false;
    s_detach_wanted = true;
}

/* Parks until someone asks for the device again. The session is already gone,
 * so the server's device is free and the console has the USB port back. */
static void bridge_wait_detached(void) {
    led_state(DONGLE_LED_DETACHED);
    ESP_LOGI(TAG, "waiting for attach (console: attach, HTTP: GET /attach)");
    /* A config change does not wake this up: saving is not presenting, and the
     * new server or device is picked up when attach actually asks for it. */
    while (!s_attach_wanted) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    s_detach_wanted = false;
    s_attach_wanted = false;
}

static void io_lock(void *ctx) {
    (void)ctx;
    xSemaphoreTake(s_io_lock, portMAX_DELAY);
}

static void io_unlock(void *ctx) {
    (void)ctx;
    xSemaphoreGive(s_io_lock);
}

static void io_shutdown(void *ctx) {
    shutdown(*(int *)ctx, SHUT_RDWR);
}

static int dial(const char *host, int port) {
    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    char service[8];
    snprintf(service, sizeof(service), "%d", port);
    if (getaddrinfo(host, service, &hints, &res) != 0 || res == NULL) {
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0) {
        /* Request/answer small headers back to back: Nagle's delay would sit
         * on every control block and payload pair. */
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    return fd;
}

static int sock_read(void *ctx, void *buf, size_t len) {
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

static int sock_write(void *ctx, const void *buf, size_t len) {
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

/* GET_DESCRIPTOR over the imported device. */
static int fetch_descriptor(usbip_client_t *c, uint8_t type, uint8_t index, uint8_t *buf,
                            size_t cap, size_t *len) {
    usbip_submit_t urb = {0};
    urb.ep = 0;
    urb.direction = USBIP_DIR_IN;
    urb.length = (uint32_t)cap;
    urb.setup[0] = 0x80; /* device-to-host, standard, device */
    urb.setup[1] = 6;    /* GET_DESCRIPTOR */
    urb.setup[2] = index;
    urb.setup[3] = type;
    urb.setup[6] = (uint8_t)(cap & 0xff);
    urb.setup[7] = (uint8_t)(cap >> 8);

    size_t actual = 0;
    int32_t status = 0;
    if (usbip_client_transfer(c, &urb, buf, cap, &actual, &status) != 0 || status != 0) {
        return -1;
    }
    *len = actual;
    return 0;
}

/* Reads the descriptors the gadget will clone, and reports the endpoint
 * mapping it will use. */
/* String descriptors are UTF-16LE; everything a device names here is ASCII. */
static void fetch_string(usbip_client_t *c, uint8_t index, char *out, size_t cap) {
    out[0] = 0;
    uint8_t buf[64];
    size_t len = 0;
    if (index == 0 || fetch_descriptor(c, USB_DT_STRING, index, buf, sizeof(buf), &len) != 0) {
        return;
    }
    if (len < 2 || buf[1] != USB_DT_STRING) {
        return;
    }
    size_t n = 0;
    for (size_t i = 2; i + 1 < len && n + 1 < cap; i += 2) {
        if (buf[i + 1] != 0) {
            break; /* not ASCII */
        }
        out[n++] = (char)buf[i];
    }
    out[n] = 0;
}

static bool probe(usbip_client_t *c) {
    uint8_t device[18];
    size_t len = 0;
    if (fetch_descriptor(c, USB_DT_DEVICE, 0, device, sizeof(device), &len) != 0 || len < 18) {
        ESP_LOGW(TAG, "no device descriptor");
        return false;
    }
    uint16_t vid = (uint16_t)(device[8] | (device[9] << 8));
    uint16_t pid = (uint16_t)(device[10] | (device[11] << 8));

    uint8_t config[DESCRIPTOR_MAX];
    size_t hdr = 0;
    if (fetch_descriptor(c, USB_DT_CONFIG, 0, config, 9, &hdr) != 0 || hdr < 9) {
        ESP_LOGW(TAG, "%04x:%04x, no configuration descriptor", vid, pid);
        return false;
    }
    size_t total = (size_t)config[2] | ((size_t)config[3] << 8);
    if (total > sizeof(config)) {
        total = sizeof(config);
    }
    size_t got = 0;
    if (fetch_descriptor(c, USB_DT_CONFIG, 0, config, total, &got) != 0) {
        ESP_LOGW(TAG, "%04x:%04x, configuration read failed", vid, pid);
        return false;
    }

    usb_config_info_t info;
    if (!usb_parse_config(config, got, &info)) {
        ESP_LOGW(TAG, "%04x:%04x, descriptors do not parse", vid, pid);
        return false;
    }

    ESP_LOGI(TAG, "%04x:%04x, %u interface(s), %u endpoint(s), %zu bytes", vid, pid,
             info.n_interfaces, info.n_endpoints, got);
    for (uint8_t i = 0; i < info.n_endpoints; i++) {
        ESP_LOGI(TAG, "  endpoint %02x, type %u, %u bytes",
                 info.endpoints[i].address, info.endpoints[i].attributes & 0x03,
                 info.endpoints[i].max_packet);
    }

    /* The host sees our addresses; the server needs the device's own. */
    gadget_endpoint_t map[GADGET_MAX_ENDPOINTS];
    uint8_t mirrored[GADGET_MAX_ENDPOINTS];
    size_t n = info.n_endpoints;
    if (n > GADGET_MAX_ENDPOINTS) {
        n = GADGET_MAX_ENDPOINTS;
    }
    for (size_t i = 0; i < n; i++) {
        mirrored[i] = (uint8_t)(i + 1);
        map[i].mirror = (uint8_t)((i + 1) | (info.endpoints[i].address & 0x80u));
        map[i].remote = info.endpoints[i].address;
        map[i].type = info.endpoints[i].attributes & 0x03u;
        map[i].interface = info.endpoints[i].interface;
        map[i].bulk_only = info.endpoints[i].bulk_only;
        map[i].max_packet = info.endpoints[i].max_packet > 64 ? 64 : info.endpoints[i].max_packet;
        map[i].remote_max_packet = info.endpoints[i].max_packet;
    }
    if (!usb_rewrite_endpoints(config, got, mirrored, n)) {
        ESP_LOGW(TAG, "endpoint rewrite failed");
        return false;
    }

    char manufacturer[40] = {0};
    char product[40] = {0};
    char serial[40] = {0};
    fetch_string(c, device[14], manufacturer, sizeof(manufacturer));
    fetch_string(c, device[15], product, sizeof(product));
    fetch_string(c, device[16], serial, sizeof(serial));

    return gadget_store(device, 18, config, got, map, n, manufacturer, product, serial) ==
           ESP_OK;
}

/* Takes the device's replies as they come and hands them to the gadget. When
 * the connection dies (the server went away, Wi-Fi dropped, the device was
 * unplugged there), the bridge starts over. */
static void reader_task(void *arg) {
    (void)arg;
    while (usbip_mirror_pump(&s_mirror) == 0) {
    }
    s_link_dead = true;
    xSemaphoreGive(s_reader_done);
    vTaskDelete(NULL);
}

static void bridge_task(void *arg) {
    dongle_config_t *cfg = arg;

    for (;;) {
        if (s_detach_wanted) {
            bridge_wait_detached();
            continue;
        }

        unsigned gen = config_generation();

        /* Nothing to mirror: the server and device can be cleared from the
         * page, and then there is no point dialing a host name that is not
         * there. Wait for one to be set. */
        if (cfg->server[0] == 0) {
            led_state(DONGLE_LED_DETACHED);
            ESP_LOGW(TAG, "no server set; waiting for one");
            while (cfg->server[0] == 0 && !s_detach_wanted && config_generation() == gen) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            if (cfg->server[0] != 0) {
                /* One was just entered: that is configuring, not presenting. */
                s_detach_wanted = true;
                s_attach_wanted = false;
            }
            continue;
        }

        led_state(DONGLE_LED_CONNECTING);
        int fd = dial(cfg->server, USBIP_DEFAULT_PORT);
        if (fd < 0) {
            ESP_LOGW(TAG, "cannot reach %s, retrying", cfg->server);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        /* The device list on one connection, the import on another: a server
         * hands the imported socket to the kernel and stops reading requests. */
        usbip_io_t lio = {.read_full = sock_read, .write_full = sock_write, .ctx = &fd};
        usbip_remote_t devices[4];
        int count = usbip_client_list(&lio, devices, 4);
        close(fd);

        if (count <= 0) {
            ESP_LOGW(TAG, "no devices exported, retrying");
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        int chosen = -1;
        for (int i = 0; i < count; i++) {
            if (cfg->busid[0] == 0 || strcmp(devices[i].busid, cfg->busid) == 0) {
                chosen = i;
                break;
            }
        }
        if (chosen < 0) {
            ESP_LOGW(TAG, "%s is not exported by %s", cfg->busid, cfg->server);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        fd = dial(cfg->server, USBIP_DEFAULT_PORT);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        usbip_io_t io = {.read_full = sock_read, .write_full = sock_write, .ctx = &fd};
        usbip_client_t client = {.io = io};
        usbip_remote_t remote;
        memset(&remote, 0, sizeof(remote));
        uint32_t status = 0;
        int rc = usbip_client_import(&client, devices[chosen].busid, &remote, &status);
        if (rc != 0) {
            ESP_LOGW(TAG, "import refused (%u)", status);
            close(fd);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        if (!probe(&client)) {
            close(fd);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        s_mirror.client = client;
        s_mirror.client.io.lock = io_lock;
        s_mirror.client.io.unlock = io_unlock;
        s_mirror.client.io.shutdown = io_shutdown;
        s_mirror.buf = s_mirror_buf;
        s_mirror.cap = sizeof(s_mirror_buf);
        s_link_dead = false;

        if (HOLD_ATTACH && !s_attach_wanted) {
            ESP_LOGW(TAG, "descriptors ready; waiting for attach (console: attach, HTTP: GET /attach)");
            while (!s_attach_wanted && !s_detach_wanted && config_generation() == gen) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            s_attach_wanted = false;
            if (s_detach_wanted || config_generation() != gen) {
                close(fd);
                continue;
            }
        }

        if (s_detach_wanted) {
            close(fd);
            continue;
        }

        console_stop();
        esp_err_t attach_err = gadget_install(&s_mirror);
        if (attach_err != ESP_OK) {
            /* The console was down while this failed, so say it again once it
             * is back: otherwise the reason is only in the log ring. */
            console_start();
            ESP_LOGE(TAG, "gadget install failed: %s", esp_err_to_name(attach_err));
            close(fd);
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        /* Only now: the gadget has taken over the mirror's hooks. The request
         * has been served, so it must not stay armed for the next round. */
        s_attach_wanted = false;
        if (xTaskCreate(reader_task, "usbip_rx", 4096, NULL, 5, NULL) != pdPASS) {
            ESP_LOGE(TAG, "cannot start the reader task");
            led_state(DONGLE_LED_DETACHED);
            gadget_uninstall();
            shutdown(fd, SHUT_RDWR);
            close(fd);
            console_start();
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        http_set_attached(true); /* the LED follows the host's attach event */

        /* Hold the session until the config changes, the link dies, or someone
         * detaches. */
        while (config_generation() == gen && !s_link_dead && !s_detach_wanted) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        if (s_link_dead) {
            ESP_LOGW(TAG, "lost %s, reconnecting", cfg->server);
        } else if (s_detach_wanted) {
            ESP_LOGI(TAG, "detaching %s", cfg->busid);
        } else {
            /* Saved, not presented: stay detached until someone attaches. */
            ESP_LOGI(TAG, "config changed; waiting for attach");
            s_detach_wanted = true;
            /* A pending attach request died with the old config; otherwise it
             * would fire here and the save would look like it attached. */
            s_attach_wanted = false;
        }
        http_set_attached(false);
        led_state(DONGLE_LED_DETACHED);
        gadget_uninstall();
        shutdown(fd, SHUT_RDWR);
        xSemaphoreTake(s_reader_done, portMAX_DELAY);
        close(fd);
        console_start();
    }
}

void bridge_start(dongle_config_t *cfg) {
    s_io_lock = xSemaphoreCreateMutex();
    s_reader_done = xSemaphoreCreateBinary();
    xTaskCreate(bridge_task, "bridge", 8192, cfg, 5, NULL);
}
