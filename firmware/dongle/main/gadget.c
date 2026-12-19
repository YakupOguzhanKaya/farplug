#include "gadget.h"

#include <string.h>

#include "led.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tusb_config.h"
#include "tinyusb_default_config.h"
#include "tusb.h"

/* TinyUSB only exports its class-driver interface through a private header.
 * usbd_app_driver_get_cb() is the documented hook for apps that bring their
 * own class, and mirror.c is what this one forwards to. */
#include "usbd_pvt.h"

#include "descriptors.h"

static const char *TAG = "gadget";

#define DESCRIPTOR_MAX 256
#define STRING_MAX 40
#define PACKET_MAX 64
/* One remote URB: a whole high-speed packet, so a USB 2.0 device behind a
 * Linux server is never asked for less than it sends (that is an overflow). */
#define CHUNK 512
/* A read has to be at least as large as one packet of the device. SuperSpeed
 * bulk endpoints send up to 1024 bytes in a packet, and asking for less than
 * that makes the device overflow the buffer instead of answering. */
#define IN_CHUNK 1024
/* OUT URBs in flight per endpoint before the host is made to wait (NAK). */
#define MAX_OUT_INFLIGHT 2
/* Tag of a control transfer; endpoint transfers are tagged with their index. */
#define TAG_CONTROL 0xffu
#define CONTROL_TIMEOUT_MS 5000
/* A partial write is sent on when the host has been quiet for a tick. At least
 * one tick, also as the worker's wait: in milliseconds it can round to zero
 * and the worker would spin. */
#define OUT_FLUSH_TICKS 1

typedef enum {
    EV_START,   /* the host configured us: open for business */
    EV_RESET,   /* bus reset: nothing of ours is armed any more */
    EV_OUT,     /* the host wrote a packet */
    EV_IN_DONE, /* the host read what we armed */
    EV_REPLY,   /* the device answered a URB */
    EV_CLEAR,   /* the host cleared a halt */
} event_kind_t;

typedef struct {
    event_kind_t kind;
    uint8_t idx;
    uint16_t len;
    int32_t status;
} gadget_event_t;

typedef struct {
    /* IN: one URB at a time to the device, then its data to the host. */
    bool waiting;
    bool sending;
    bool zlp_after;
    uint16_t in_len;
    /* The UDC moves these with DMA, which wants a word boundary: a buffer two
     * bytes off makes every packet the host sends arrive two bytes late, and a
     * mass-storage command block then starts with a corrupt signature. */
    uint8_t in_buf[IN_CHUNK] __attribute__((aligned(4)));
    bool retry;
    TickType_t retry_at;
    /* OUT: host packets gathered into one URB. */
    bool armed;
    uint8_t inflight;
    uint8_t packet[PACKET_MAX] __attribute__((aligned(4)));
    uint16_t acc_len;
    uint8_t acc[CHUNK] __attribute__((aligned(4)));
    TickType_t last_packet;
    bool halted;
} ep_state_t;

static uint8_t s_device[18];
static size_t s_device_len;
static uint8_t s_config[DESCRIPTOR_MAX];
static size_t s_config_len;
static gadget_endpoint_t s_endpoints[GADGET_MAX_ENDPOINTS];
static size_t s_endpoint_count;
static char s_strings[3][STRING_MAX];
static const char *s_string_ptrs[4];

static usbip_mirror_t *s_mirror;
static bool s_installed;
static uint8_t s_rhport;

/* Endpoint state belongs to the worker; the reader and TinyUSB only queue. */
static QueueHandle_t s_events;
static ep_state_t s_eps[GADGET_MAX_ENDPOINTS];
/* Held while TinyUSB is touched from the worker, and while it is torn down. */
static SemaphoreHandle_t s_usb_lock;
static volatile bool s_active;

/* Whether the class driver should be part of the TinyUSB device. It must be 0
 * while the console's own CDC device owns the port: a registered driver gets
 * its reset and open callbacks from any device, and ours has no queue then. */
static volatile bool s_driver_wanted;
static TaskHandle_t s_worker;

/* A control transfer forwarded from the TinyUSB task, which waits for it. */
static SemaphoreHandle_t s_ctrl_done;
static uint8_t s_ctrl_buf[256] __attribute__((aligned(4)));
static uint8_t s_ctrl_setup[8];
static size_t s_ctrl_len;
static int32_t s_ctrl_status;
static bool s_ctrl_out_pending;

static void post(event_kind_t kind, uint8_t idx, uint16_t len, int32_t status) {
    if (s_events == NULL) {
        return; /* TinyUSB is up for the console, not for a mirrored device */
    }
    gadget_event_t ev = {.kind = kind, .idx = idx, .len = len, .status = status};
    xQueueSend(s_events, &ev, 0);
}

static int endpoint_index(uint8_t mirror_addr) {
    for (size_t i = 0; i < s_endpoint_count; i++) {
        if (s_endpoints[i].mirror == mirror_addr) {
            return (int)i;
        }
    }
    return -1;
}

static bool is_in(int idx) {
    return (s_endpoints[idx].mirror & 0x80u) != 0;
}

/* --- completions, from the reader task ----------------------------------- */

static void on_complete(void *ctx, uint32_t tag, int32_t status, const uint8_t *data,
                        size_t len, const usbip_iso_desc_t *descs, size_t n_descs) {
    (void)ctx;
    (void)descs;
    (void)n_descs;
    if (tag == TAG_CONTROL) {
        size_t n = len < sizeof(s_ctrl_buf) ? len : sizeof(s_ctrl_buf);
        if (data != NULL && n > 0) {
            memcpy(s_ctrl_buf, data, n);
        }
        s_ctrl_len = n;
        s_ctrl_status = status;
        xSemaphoreGive(s_ctrl_done);
        return;
    }
    if (tag >= s_endpoint_count) {
        return;
    }
    if (is_in((int)tag)) {
        /* Safe without a lock: the buffer is only refilled by the one URB
         * outstanding, and only sent once this event is handled. */
        size_t n = len < IN_CHUNK ? len : IN_CHUNK;
        if (data != NULL && n > 0) {
            memcpy(s_eps[tag].in_buf, data, n);
        }
        len = n;
    }
    post(EV_REPLY, (uint8_t)tag, (uint16_t)len, status);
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

/* How much to ask the device for at once. A bulk read may span several
 * packets and ends at the first short one. An interrupt read is one report:
 * asking for more would wait for a second report. */
static size_t in_request(int idx) {
    size_t mps = s_endpoints[idx].remote_max_packet;
    if (s_endpoints[idx].type == USB_XFER_INTERRUPT) {
        size_t n = mps == 0 ? PACKET_MAX : mps;
        return n > IN_CHUNK ? IN_CHUNK : n;
    }
    /* At least one whole packet of the device: it is what the device answers
     * in, and a smaller buffer is an overflow rather than a short read. */
    size_t n = mps > CHUNK ? mps : CHUNK;
    return n > IN_CHUNK ? IN_CHUNK : n;
}

static void request_in(int idx) {
    ep_state_t *ep = &s_eps[idx];
    if (ep->waiting || ep->sending || ep->halted) {
        return;
    }
    usbip_submit_t urb = build_urb(idx, true, in_request(idx));
    if (usbip_mirror_submit(s_mirror, &urb, NULL, 0, (uint32_t)idx) == 0) {
        ep->waiting = true;
    }
}

static bool usb_xfer(int idx, uint8_t *buf, uint16_t len) {
    uint8_t addr = s_endpoints[idx].mirror;
    return usbd_edpt_claim(s_rhport, addr) && usbd_edpt_xfer(s_rhport, addr, buf, len, false);
}

static void arm_out(int idx) {
    ep_state_t *ep = &s_eps[idx];
    if (ep->armed || ep->halted || ep->inflight >= MAX_OUT_INFLIGHT) {
        return;
    }
    if (usb_xfer(idx, ep->packet, s_endpoints[idx].max_packet)) {
        ep->armed = true;
    }
}

static void flush_out(int idx) {
    ep_state_t *ep = &s_eps[idx];
    if (ep->acc_len == 0) {
        return;
    }
    usbip_submit_t urb = build_urb(idx, false, ep->acc_len);
    if (usbip_mirror_submit(s_mirror, &urb, ep->acc, ep->acc_len, (uint32_t)idx) == 0) {
        ep->inflight++;
    }
    ep->acc_len = 0;
}

/* A packet from the host. A full-speed device takes each full packet as it
 * comes. A high-speed one would take a 64-byte URB as a short packet, the end
 * of the transfer, so packets are gathered until a short one, a full 512, or
 * a pause. */
static void on_out(int idx, uint16_t len) {
    ep_state_t *ep = &s_eps[idx];
    ep->armed = false;
    if (len > PACKET_MAX) {
        len = PACKET_MAX;
    }
    memcpy(ep->acc + ep->acc_len, ep->packet, len);
    ep->acc_len = (uint16_t)(ep->acc_len + len);
    ep->last_packet = xTaskGetTickCount();
    bool short_packet = len < s_endpoints[idx].max_packet;
    if (short_packet || ep->acc_len + PACKET_MAX > CHUNK ||
        s_endpoints[idx].remote_max_packet <= s_endpoints[idx].max_packet) {
        flush_out(idx);
    }
    arm_out(idx);
}

static void on_reply(int idx, uint16_t len, int32_t status) {
    ep_state_t *ep = &s_eps[idx];
    uint8_t addr = s_endpoints[idx].mirror;

    if (!is_in(idx)) {
        if (ep->inflight > 0) {
            ep->inflight--;
        }
        if (status == -USBIP_EPIPE) {
            ep->halted = true;
            usbd_edpt_stall(s_rhport, addr);
        }
        arm_out(idx);
        return;
    }

    ep->waiting = false;
    if (status == -USBIP_EPIPE) {
        /* The device stalled: so do we, and the host clears it with
         * CLEAR_FEATURE, which goes to the device too. */
        ep->halted = true;
        usbd_edpt_stall(s_rhport, addr);
        return;
    }
    if (status != 0) {
        /* Tried again shortly, from the worker's tick, so a device that keeps
         * failing does not get hammered. */
        ESP_LOGW(TAG, "read on %02x failed: %d", s_endpoints[idx].remote, (int)status);
        ep->retry = true;
        ep->retry_at = xTaskGetTickCount() + pdMS_TO_TICKS(100);
        return;
    }

    /* Our packets are 64 bytes. A transfer that the device ended short, on a
     * multiple of 64, looks unfinished to the host unless a zero-length
     * packet follows; one that came back empty is that packet. */
    uint16_t mps = s_endpoints[idx].max_packet;
    ep->zlp_after = len > 0 && len < in_request(idx) && mps != 0 && len % mps == 0 &&
                    s_endpoints[idx].type == USB_XFER_BULK;
    ep->in_len = len;
    if (usb_xfer(idx, ep->in_buf, len)) {
        ep->sending = true;
    } else {
        ESP_LOGW(TAG, "cannot hand %u bytes to the host on %02x", len, addr);
    }
}

static void on_in_done(int idx) {
    ep_state_t *ep = &s_eps[idx];
    ep->sending = false;
    if (ep->zlp_after) {
        ep->zlp_after = false;
        if (usb_xfer(idx, ep->in_buf, 0)) {
            ep->sending = true;
            return;
        }
    }
    request_in(idx);
}

static void on_start(void) {
    for (size_t i = 0; i < s_endpoint_count; i++) {
        ep_state_t *ep = &s_eps[i];
        /* Endpoints were just opened: nothing is armed or being sent. URBs
         * already at the device still come back and are accounted for. */
        ep->armed = false;
        ep->sending = false;
        ep->zlp_after = false;
        ep->halted = false;
        ep->acc_len = 0;
        if (is_in((int)i)) {
            request_in((int)i);
        } else {
            arm_out((int)i);
        }
    }
}

static void handle(const gadget_event_t *ev) {
    int idx = ev->idx;
    switch (ev->kind) {
    case EV_START:
        on_start();
        break;
    case EV_RESET:
        for (size_t i = 0; i < s_endpoint_count; i++) {
            s_eps[i].armed = false;
            s_eps[i].sending = false;
        }
        break;
    case EV_OUT:
        on_out(idx, ev->len);
        break;
    case EV_IN_DONE:
        on_in_done(idx);
        break;
    case EV_REPLY:
        on_reply(idx, ev->len, ev->status);
        break;
    case EV_CLEAR:
        s_eps[idx].halted = false;
        if (is_in(idx)) {
            request_in(idx);
        } else {
            arm_out(idx);
        }
        break;
    }
}

static void worker_task(void *arg) {
    (void)arg;
    for (;;) {
        gadget_event_t ev;
        bool got = xQueueReceive(s_events, &ev, OUT_FLUSH_TICKS) == pdTRUE;
        xSemaphoreTake(s_usb_lock, portMAX_DELAY);
        if (s_active) {
            if (got && (ev.kind == EV_START || ev.kind == EV_RESET ||
                        ev.idx < s_endpoint_count)) {
                handle(&ev);
            }
            TickType_t now = xTaskGetTickCount();
            for (size_t i = 0; i < s_endpoint_count; i++) {
                ep_state_t *ep = &s_eps[i];
                if (ep->acc_len > 0 && now - ep->last_packet >= OUT_FLUSH_TICKS) {
                    flush_out((int)i);
                    arm_out((int)i);
                }
                if (ep->retry && (int32_t)(now - ep->retry_at) >= 0) {
                    ep->retry = false;
                    request_in((int)i);
                }
            }
        }
        xSemaphoreGive(s_usb_lock);
    }
}

/* --- the class driver ---------------------------------------------------- */

static void gd_init(void) {}

static bool gd_deinit(void) {
    return true;
}

static void gd_reset(uint8_t rhport) {
    (void)rhport;
    if (!s_active) {
        return;
    }
    post(EV_RESET, 0, 0, 0);
}

/* Called once per interface when the host sets the configuration. */
static uint16_t gd_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len) {
    if (itf->bLength < sizeof(tusb_desc_interface_t)) {
        return 0;
    }
    uint16_t consumed = itf->bLength;
    uint8_t const *desc = (uint8_t const *)itf + itf->bLength;
    uint8_t const *end = (uint8_t const *)itf + max_len;

    /* Class-specific descriptors (HID, CDC functional) sit between the
     * interface and its endpoints; they are ours to skip. */
    while (desc + 2 <= end && consumed + 2 <= max_len) {
        if (desc[1] == TUSB_DESC_INTERFACE || desc[1] == TUSB_DESC_INTERFACE_ASSOCIATION ||
            desc[0] < 2) {
            break;
        }
        if (desc[1] == TUSB_DESC_ENDPOINT && desc[0] >= sizeof(tusb_desc_endpoint_t)) {
            tusb_desc_endpoint_t const *ep = (tusb_desc_endpoint_t const *)desc;
            if (endpoint_index(ep->bEndpointAddress) < 0 || !usbd_edpt_open(rhport, ep)) {
                ESP_LOGW(TAG, "cannot open endpoint %02x", ep->bEndpointAddress);
            }
        }
        consumed = (uint16_t)(consumed + desc[0]);
        desc += desc[0];
    }
    post(EV_START, 0, 0, 0);
    return consumed;
}

static void setup_bytes(tusb_control_request_t const *r) {
    uint16_t index = r->wIndex;
    /* A request to an endpoint names it by our address; the device knows it
     * by its own. */
    if (r->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT) {
        int idx = endpoint_index((uint8_t)(index & 0xff));
        if (idx >= 0) {
            index = (uint16_t)((index & 0xff00u) | s_endpoints[idx].remote);
        }
    }
    s_ctrl_setup[0] = r->bmRequestType;
    s_ctrl_setup[1] = r->bRequest;
    s_ctrl_setup[2] = (uint8_t)(r->wValue & 0xff);
    s_ctrl_setup[3] = (uint8_t)(r->wValue >> 8);
    s_ctrl_setup[4] = (uint8_t)(index & 0xff);
    s_ctrl_setup[5] = (uint8_t)(index >> 8);
    s_ctrl_setup[6] = (uint8_t)(r->wLength & 0xff);
    s_ctrl_setup[7] = (uint8_t)(r->wLength >> 8);
}

/* Runs one control transfer against the device and waits for it. This blocks
 * the TinyUSB task for a round trip; the host allows a control request five
 * seconds, and the reader task delivers the answer independently. */
static bool forward_control(bool in, uint16_t len) {
    if (len > sizeof(s_ctrl_buf)) {
        return false;
    }
    usbip_submit_t urb = {0};
    urb.ep = 0;
    urb.direction = in ? USBIP_DIR_IN : USBIP_DIR_OUT;
    urb.length = len;
    memcpy(urb.setup, s_ctrl_setup, 8);

    xSemaphoreTake(s_ctrl_done, 0);
    s_ctrl_status = -1;
    s_ctrl_len = 0;
    if (usbip_mirror_submit(s_mirror, &urb, in ? NULL : s_ctrl_buf, in ? 0 : len,
                            TAG_CONTROL) != 0) {
        return false;
    }
    if (xSemaphoreTake(s_ctrl_done, pdMS_TO_TICKS(CONTROL_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "control request %02x/%02x timed out", s_ctrl_setup[0], s_ctrl_setup[1]);
        return false;
    }
    return s_ctrl_status == 0;
}

/* Everything class- or vendor-specific, and the standard requests TinyUSB
 * leaves to the owner of an interface or endpoint, belong to the device. */
static bool gd_control_xfer(uint8_t rhport, uint8_t stage,
                            tusb_control_request_t const *request) {
    if (stage == CONTROL_STAGE_SETUP) {
        const bool standard = request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD;
        const bool to_endpoint = request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT;
        if (standard && to_endpoint) {
            /* TinyUSB has already answered and cleared our side. A halt we
             * passed through is real on the device too, so it is cleared
             * there as well before the endpoint is used again. */
            if (request->bRequest == TUSB_REQ_CLEAR_FEATURE &&
                request->wValue == TUSB_REQ_FEATURE_EDPT_HALT) {
                setup_bytes(request);
                forward_control(false, 0);
                int idx = endpoint_index((uint8_t)(request->wIndex & 0xff));
                if (idx >= 0) {
                    post(EV_CLEAR, (uint8_t)idx, 0, 0);
                }
            }
            return true;
        }

        setup_bytes(request);
        bool in = (request->bmRequestType & 0x80u) != 0;
        uint16_t len = request->wLength;
        if (len > sizeof(s_ctrl_buf)) {
            len = sizeof(s_ctrl_buf);
        }
        if (!in && len > 0) {
            /* The payload arrives in the data stage; forward it then. */
            s_ctrl_out_pending = true;
            return tud_control_xfer(rhport, request, s_ctrl_buf, len);
        }
        if (!forward_control(in, len)) {
            return false; /* the device stalled, so the host sees a stall */
        }
        if (!in) {
            return tud_control_status(rhport, request);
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

/* TinyUSB sends every vendor request here, whatever its recipient, never to a
 * class driver. Serial adapters (FTDI, CP210x, CH34x) are configured this
 * way. */
bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage,
                                tusb_control_request_t const *request) {
    if (!s_active) {
        return false;
    }
    return gd_control_xfer(rhport, stage, request);
}

static bool gd_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result,
                       uint32_t xferred_bytes) {
    (void)rhport;
    int idx = endpoint_index(ep_addr);
    if (idx < 0) {
        return false;
    }
    if ((ep_addr & 0x80u) != 0) {
        post(EV_IN_DONE, (uint8_t)idx, 0, 0);
    } else {
        uint16_t len = (uint16_t)(result == XFER_RESULT_SUCCESS ? xferred_bytes : 0);
        post(EV_OUT, (uint8_t)idx, len, 0);
    }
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
    *driver_count = s_driver_wanted ? 1 : 0;
    return s_drivers;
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

    /* bMaxPacketSize0 belongs to the gadget, not to the device we cloned: the
     * host reads the descriptor in packets of that size, and TinyUSB answers
     * with CFG_TUD_ENDPOINT0_SIZE. Copying the device's value (often 8) makes
     * the very first descriptor read fail. */
    s_device[7] = CFG_TUD_ENDPOINT0_SIZE;
    s_device_len = sizeof(s_device);
    memcpy(s_config, config, config_len);
    s_config_len = config_len;
    memcpy(s_endpoints, endpoints, n_endpoints * sizeof(*endpoints));
    s_endpoint_count = n_endpoints;

    /* esp_tinyusb serves strings from a table whose entry 0 is the language
     * list, so the device's own indices are renumbered 1, 2 and 3. */
    static const char langid[] = {0x09, 0x04}; /* en-US */
    const char *names[3] = {manufacturer, product, serial};
    s_string_ptrs[0] = langid;
    for (int i = 0; i < 3; i++) {
        strncpy(s_strings[i], names[i] != NULL ? names[i] : "", STRING_MAX - 1);
        s_string_ptrs[i + 1] = s_strings[i];
        s_device[14 + i] = s_strings[i][0] != 0 ? (uint8_t)(i + 1) : 0;
    }

    ESP_LOGI(TAG, "stored %04x:%04x, %u endpoint(s)", s_device[8] | (s_device[9] << 8),
             s_device[10] | (s_device[11] << 8), (unsigned)n_endpoints);
    return ESP_OK;
}

/* The host is the one that knows when the device has actually been taken:
 * green the moment install returns is a lie of up to a second. */
static void on_usb_event(tinyusb_event_t *event, void *arg) {
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        if (s_installed && s_active) {
            led_state(DONGLE_LED_ATTACHED);
        }
        break;
    case TINYUSB_EVENT_DETACHED:
        if (s_installed) {
            led_state(DONGLE_LED_DETACHED);
        }
        break;
    default:
        break;
    }
}

esp_err_t gadget_install(usbip_mirror_t *mirror) {
    if (s_device_len == 0 || s_config_len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_events == NULL) {
        s_events = xQueueCreate(32, sizeof(gadget_event_t));
        s_usb_lock = xSemaphoreCreateMutex();
        s_ctrl_done = xSemaphoreCreateBinary();
        if (s_events == NULL || s_usb_lock == NULL || s_ctrl_done == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_installed) {
        return ESP_OK;
    }

    s_mirror = mirror;
    mirror->hooks.complete = on_complete;
    mirror->hooks.unlinked = NULL;
    mirror->hooks.ctx = NULL;

    /* Events queued for the previous device mean nothing now. */
    gadget_event_t drop;
    while (xQueueReceive(s_events, &drop, 0) == pdTRUE) {
    }
    memset(s_eps, 0, sizeof(s_eps));

    tinyusb_config_t cfg = TINYUSB_CONFIG_FULL_SPEED(NULL, NULL);
    cfg.descriptor.device = (const tusb_desc_device_t *)s_device;
    cfg.descriptor.full_speed_config = s_config;
    cfg.descriptor.string = s_string_ptrs;
    cfg.descriptor.string_count = 4;
    cfg.event_cb = on_usb_event;
    cfg.event_arg = NULL;

    xSemaphoreTake(s_usb_lock, portMAX_DELAY);
    s_driver_wanted = true;
    esp_err_t err = tinyusb_driver_install(&cfg);
    if (err == ESP_OK) {
        s_rhport = 0;
        s_installed = true;
        s_active = true;
    }
    xSemaphoreGive(s_usb_lock);
    if (err != ESP_OK) {
        s_driver_wanted = false;
        ESP_LOGE(TAG, "tinyusb_driver_install: %s", esp_err_to_name(err));
        return err;
    }
    if (s_worker == NULL) {
        xTaskCreate(worker_task, "gadget", 6144, NULL, 4, &s_worker);
    }
    ESP_LOGI(TAG, "enumerating to the host");
    return ESP_OK;
}

void gadget_uninstall(void) {
    if (!s_installed) {
        return;
    }
    xSemaphoreTake(s_usb_lock, portMAX_DELAY);
    s_active = false;
    s_driver_wanted = false;
    tinyusb_driver_uninstall();
    s_installed = false;
    xSemaphoreGive(s_usb_lock);
    /* A control request still waiting on the device gives up now. */
    xSemaphoreGive(s_ctrl_done);
    ESP_LOGI(TAG, "gadget removed from the host");
}
