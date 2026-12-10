#include "gadget.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tusb.h"

/* TinyUSB only exports its class-driver interface through a private header.
 * usbd_app_driver_get_cb() is the documented hook for apps that bring their
 * own class, and mirror.c is what this one forwards to. */
#include "usbd_pvt.h"

static const char *TAG = "gadget";

#define DESCRIPTOR_MAX 256
#define STRING_MAX 40
#define PACKET_MAX 64

/* One completion waiting for the worker. */
typedef struct {
    uint8_t endpoint; /* index into s_endpoints */
    uint16_t length;
} gadget_event_t;

static uint8_t s_device[18];
static size_t s_device_len;
static uint8_t s_config[DESCRIPTOR_MAX];
static size_t s_config_len;
static gadget_endpoint_t s_endpoints[GADGET_MAX_ENDPOINTS];
static size_t s_endpoint_count;
static char s_strings[3][STRING_MAX];
static const char *s_string_ptrs[3];

static usbip_mirror_t *s_mirror;
static bool s_installed;
static bool s_worker;
static uint8_t s_rhport;

static QueueHandle_t s_events;
static uint8_t s_out_buf[GADGET_MAX_ENDPOINTS][PACKET_MAX];
static uint16_t s_out_len[GADGET_MAX_ENDPOINTS];
static bool s_out_armed[GADGET_MAX_ENDPOINTS];
static bool s_in_armed[GADGET_MAX_ENDPOINTS];
static uint8_t s_in_buf[GADGET_MAX_ENDPOINTS][PACKET_MAX];
/* The mirror is synchronous, so at most one IN transfer is in flight. */
static int s_in_flight = -1;

/* Control transfers are done in two steps when the host sends data: the setup
 * stage receives into a buffer, the data stage forwards it. */
static uint8_t s_ctrl_buf[256];
static uint8_t s_ctrl_setup[8];
static bool s_ctrl_out_pending;
static bool s_ctrl_capture;
static size_t s_ctrl_len;
static int32_t s_ctrl_status;

/* Called by the mirror when the device answered. An IN completion becomes a
 * transfer to the host; an OUT completion needs nothing. */
static int gadget_complete(void *ctx, uint32_t seq, int32_t status, const uint8_t *data,
                           size_t len, const usbip_iso_desc_t *descs, size_t n_descs) {
    (void)ctx;
    (void)seq;
    (void)descs;
    (void)n_descs;
    if (s_ctrl_capture) {
        if (data != NULL && len <= sizeof(s_ctrl_buf)) {
            memcpy(s_ctrl_buf, data, len);
        }
        s_ctrl_len = status == 0 ? len : 0;
        s_ctrl_status = status;
        return 0;
    }

    int idx = s_in_flight;
    if (idx < 0 || (s_endpoints[idx].mirror & 0x80u) == 0) {
        return 0;
    }
    if (status != 0 || len == 0 || data == NULL) {
        return 0;
    }
    if (len > PACKET_MAX) {
        len = PACKET_MAX;
    }
    memcpy(s_in_buf[idx], data, len);
    if (usbd_edpt_xfer(s_rhport, s_endpoints[idx].mirror, s_in_buf[idx], (uint16_t)len,
                       false)) {
        s_in_armed[idx] = true;
    }
    return 0;
}

static int endpoint_index(uint8_t mirror_addr) {
    for (size_t i = 0; i < s_endpoint_count; i++) {
        if (s_endpoints[i].mirror == mirror_addr) {
            return (int)i;
        }
    }
    return -1;
}

static void arm_out(int rhport, int idx) {
    if (s_out_armed[idx]) {
        return;
    }
    uint8_t addr = s_endpoints[idx].mirror;
    if (usbd_edpt_xfer((uint8_t)rhport, addr, s_out_buf[idx], s_endpoints[idx].max_packet,
                       false)) {
        s_out_armed[idx] = true;
    }
}

/* --- the class driver ---------------------------------------------------- */

static void gd_init(void) {}

static bool gd_deinit(void) {
    return true;
}

static void gd_reset(uint8_t rhport) {
    (void)rhport;
    for (size_t i = 0; i < s_endpoint_count; i++) {
        s_out_armed[i] = false;
        s_in_armed[i] = false;
        s_out_len[i] = 0;
    }
}

/* Called once per interface when the host sets the configuration: this is
 * where the endpoints are opened and the first OUT transfer is armed. */
static uint16_t gd_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len) {
    if (itf->bLength < sizeof(tusb_desc_interface_t)) {
        return 0;
    }
    uint16_t consumed = itf->bLength;
    uint8_t const *desc = (uint8_t const *)itf + itf->bLength;
    uint8_t const *end = (uint8_t const *)itf + max_len;

    while (desc + 2 <= end && consumed + 2 <= max_len) {
        if (desc[1] != TUSB_DESC_ENDPOINT || desc[0] < sizeof(tusb_desc_endpoint_t)) {
            break;
        }
        tusb_desc_endpoint_t const *ep = (tusb_desc_endpoint_t const *)desc;
        int idx = endpoint_index(ep->bEndpointAddress);
        if (idx < 0 || !usbd_edpt_open(rhport, ep)) {
            ESP_LOGW(TAG, "cannot open endpoint %02x", ep->bEndpointAddress);
        } else if ((ep->bEndpointAddress & 0x80u) == 0) {
            arm_out(rhport, idx);
        }
        consumed = (uint16_t)(consumed + ep->bLength);
        desc += ep->bLength;
    }
    return consumed;
}

static void setup_bytes(tusb_control_request_t const *r) {
    s_ctrl_setup[0] = r->bmRequestType;
    s_ctrl_setup[1] = r->bRequest;
    s_ctrl_setup[2] = (uint8_t)(r->wValue & 0xff);
    s_ctrl_setup[3] = (uint8_t)(r->wValue >> 8);
    s_ctrl_setup[4] = (uint8_t)(r->wIndex & 0xff);
    s_ctrl_setup[5] = (uint8_t)(r->wIndex >> 8);
    s_ctrl_setup[6] = (uint8_t)(r->wLength & 0xff);
    s_ctrl_setup[7] = (uint8_t)(r->wLength >> 8);
}

/* Runs one control transfer against the device. Blocks for the length of a
 * round trip, in the USB task: a class request that needs the device is rare,
 * and the alternative is a deferred state machine this does not need yet. */
static bool forward_control(bool in, uint16_t len) {
    if (len > sizeof(s_ctrl_buf)) {
        return false;
    }
    usbip_submit_t urb = {0};
    urb.ep = 0;
    urb.direction = in ? USBIP_DIR_IN : USBIP_DIR_OUT;
    urb.length = len;
    memcpy(urb.setup, s_ctrl_setup, 8);

    s_ctrl_capture = true;
    s_ctrl_status = -1;
    s_ctrl_len = 0;
    int rc = usbip_mirror_submit(s_mirror, &urb, in ? NULL : s_ctrl_buf, in ? 0 : len);
    s_ctrl_capture = false;
    return rc == 0 && s_ctrl_status == 0;
}

/* Standard requests that the stack leaves to the owner of the endpoint, and
 * everything class- or vendor-specific, which belongs to the device. */
static bool gd_control_xfer(uint8_t rhport, uint8_t stage,
                            tusb_control_request_t const *request) {
    if (stage == CONTROL_STAGE_SETUP) {
        const bool standard = request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD;
        const bool to_endpoint = request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT;
        if (standard && to_endpoint && request->bRequest == TUSB_REQ_CLEAR_FEATURE &&
            request->wValue == TUSB_REQ_FEATURE_EDPT_HALT) {
            /* Recovering from a stall we passed through: the endpoint state is
             * ours, the device never saw it. */
            usbd_edpt_clear_stall(rhport, (uint8_t)(request->wIndex & 0xff));
            return true;
        }

        setup_bytes(request);
        bool in = (request->bmRequestType & 0x80u) != 0;
        uint16_t len = request->wLength;
        if (len > sizeof(s_ctrl_buf)) {
            len = sizeof(s_ctrl_buf);
        }
        if (!in) {
            /* Wait for the data stage before forwarding: the payload is not
             * here yet. */
            s_ctrl_out_pending = true;
            return tud_control_xfer(rhport, request, s_ctrl_buf, len);
        }
        if (!forward_control(true, len)) {
            return false; /* the device stalled, so the host sees a stall */
        }
        return tud_control_xfer(rhport, request, s_ctrl_buf, (uint16_t)s_ctrl_len);
    }

    if (stage == CONTROL_STAGE_DATA && s_ctrl_out_pending) {
        s_ctrl_out_pending = false;
        uint16_t len = request->wLength;
        if (len > sizeof(s_ctrl_buf)) {
            len = sizeof(s_ctrl_buf);
        }
        return forward_control(false, len);
    }
    return true;
}

static bool gd_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result,
                       uint32_t xferred_bytes) {
    (void)rhport;
    int idx = endpoint_index(ep_addr);
    if (idx < 0) {
        return false;
    }
    if ((ep_addr & 0x80u) != 0) {
        s_in_armed[idx] = false;
        return true;
    }

    s_out_armed[idx] = false;
    s_out_len[idx] = (uint16_t)(result == XFER_RESULT_SUCCESS ? xferred_bytes : 0);
    gadget_event_t ev = {.endpoint = (uint8_t)idx, .length = s_out_len[idx]};
    xQueueSend(s_events, &ev, 0);
    return true;
}

static usbd_class_driver_t const s_drivers[] = {
    {
        .name = "farplug-mirror",
        .init = gd_init,
        .deinit = gd_deinit,
        .reset = gd_reset,
        .open = gd_open,
        .control_xfer_cb = gd_control_xfer,
        .xfer_cb = gd_xfer_cb,
        .xfer_isr = NULL,
        .sof = NULL,
    },
};

usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *driver_count) {
    *driver_count = 1;
    return s_drivers;
}

/* --- the worker ---------------------------------------------------------- */

static usbip_submit_t build_urb(int idx, bool in, size_t length) {
    usbip_submit_t urb;
    memset(&urb, 0, sizeof(urb));
    urb.ep = s_endpoints[idx].remote & 0x0fu;
    urb.direction = in ? USBIP_DIR_IN : USBIP_DIR_OUT;
    urb.length = (uint32_t)length;
    return urb;
}

static void worker_task(void *arg) {
    (void)arg;
    for (;;) {
        gadget_event_t ev;
        if (xQueueReceive(s_events, &ev, pdMS_TO_TICKS(50)) == pdTRUE) {
            int idx = ev.endpoint;
            if (ev.length == 0) {
                arm_out(s_rhport, idx);
                continue;
            }
            usbip_submit_t urb = build_urb(idx, false, ev.length);
            if (usbip_mirror_submit(s_mirror, &urb, s_out_buf[idx], ev.length) != 0) {
                ESP_LOGW(TAG, "session lost on OUT");
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            arm_out(s_rhport, idx);
        }

        /* Keep one IN transfer in flight per IN endpoint: a host reads by
         * issuing IN tokens, and has no other way to ask. */
        for (size_t i = 0; i < s_endpoint_count; i++) {
            if ((s_endpoints[i].mirror & 0x80u) == 0 || s_in_armed[i]) {
                continue;
            }
            usbip_submit_t urb = build_urb((int)i, true, s_endpoints[i].max_packet);
            s_in_flight = (int)i;
            int rc = usbip_mirror_submit(s_mirror, &urb, NULL, 0);
            bool armed = s_in_armed[i];
            s_in_flight = -1;
            if (rc != 0) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            } else if (!armed) {
                /* Nothing to hand the host yet; do not spin on the device. */
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }
}

/* --- installation -------------------------------------------------------- */

esp_err_t gadget_store(const uint8_t *device, size_t device_len, const uint8_t *config,
                       size_t config_len, const gadget_endpoint_t *endpoints,
                       size_t n_endpoints, const char *manufacturer, const char *product,
                       const char *serial) {
    if (device_len < sizeof(s_device) || config_len == 0 || config_len > sizeof(s_config) ||
        n_endpoints > GADGET_MAX_ENDPOINTS) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(s_device, device, sizeof(s_device));
    s_device_len = sizeof(s_device);
    memcpy(s_config, config, config_len);
    s_config_len = config_len;
    memcpy(s_endpoints, endpoints, n_endpoints * sizeof(*endpoints));
    s_endpoint_count = n_endpoints;

    strncpy(s_strings[0], manufacturer != NULL ? manufacturer : "", STRING_MAX - 1);
    strncpy(s_strings[1], product != NULL ? product : "", STRING_MAX - 1);
    strncpy(s_strings[2], serial != NULL ? serial : "", STRING_MAX - 1);
    for (int i = 0; i < 3; i++) {
        s_string_ptrs[i] = s_strings[i];
    }

    ESP_LOGI(TAG, "stored %04x:%04x, %u endpoint(s)", s_device[8] | (s_device[9] << 8),
             s_device[10] | (s_device[11] << 8), (unsigned)n_endpoints);
    return ESP_OK;
}

esp_err_t gadget_install(usbip_mirror_t *mirror) {
    if (s_device_len == 0 || s_config_len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    s_mirror = mirror;
    mirror->hooks.complete = gadget_complete;
    mirror->hooks.ctx = NULL;

    if (!s_installed) {
        if (s_events == NULL) {
            s_events = xQueueCreate(8, sizeof(gadget_event_t));
            if (s_events == NULL) {
                return ESP_ERR_NO_MEM;
            }
        }
        /* Events queued for the previous device mean nothing now. */
        gadget_event_t drop;
        while (xQueueReceive(s_events, &drop, 0) == pdTRUE) {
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
        s_rhport = 0;
        s_installed = true;
        if (!s_worker) {
            s_worker = xTaskCreate(worker_task, "gadget", 6144, NULL, 4, NULL) == pdPASS;
        }
        ESP_LOGI(TAG, "enumerating to the host");
    }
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
