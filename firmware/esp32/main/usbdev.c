#include "usbdev.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_host.h"

#include "usbip_proto.h"

static const char *TAG = "usbdev";

/* Every URB gets its own usb_transfer_t, because the client keeps reads
 * pending on idle endpoints and expects everything else to keep moving. Small
 * slots cover control requests, interrupt reports and serial traffic; the
 * large one carries mass-storage and print blocks, in chunks of its DMA
 * buffer. */
#define SMALL_SLOTS 6
#define SMALL_SIZE 4096
#define LARGE_CHUNK 16384
#define NUM_SLOTS (SMALL_SLOTS + 1)
#define LARGE_SLOT SMALL_SLOTS
#define SETUP_LEN 8

/* Largest URB accepted: what a mass-storage driver asks for in one go. */
#define MAX_URB_PSRAM (128 * 1024)
#define MAX_URB_INTERNAL (16 * 1024)

#define MAX_INTERFACES 8
/* Endpoint table index: number, plus 16 for IN. */
#define EP_INDEX(addr) (((addr) & 0x0f) | (((addr) & 0x80) ? 16 : 0))

/* Linux sets this in transfer_flags when a bulk OUT must end in a short
 * packet. */
#define URB_ZERO_PACKET 0x0040u

typedef enum { SLOT_FREE, SLOT_BUSY, SLOT_PARKED } slot_state_t;

typedef struct {
    usb_transfer_t *xfer;
    uint8_t *assembly; /* whole payload of a chunked URB; NULL for small slots */
    slot_state_t state;
    uint32_t gen;      /* bumped on every reuse, so stale events are ignored */
    usbip_session_t *session;
    uint32_t seqnum;
    uint8_t ep_addr;   /* 0 for control, else with the direction bit */
    bool in;
    bool cancelled;    /* the client unlinked it, or its session ended */
    bool zero_packet;
    uint8_t setup[SETUP_LEN];
    size_t length;     /* what the client asked for */
    size_t done;       /* moved so far */
    size_t chunk;      /* asked of usb_host in the current chunk */
} slot_t;

typedef struct {
    bool present;
    uint16_t mps;
    uint8_t iface;
    bool halted; /* stalled, or being reset; transfers wait parked */
} endpoint_t;

typedef struct {
    uint8_t number;
    uint8_t alt;
} iface_t;

typedef enum { EV_NEW_DEV, EV_DEV_GONE, EV_XFER, EV_CANCEL } event_kind_t;

typedef struct {
    event_kind_t kind;
    uint8_t arg; /* device address, or slot index */
    uint32_t gen;
} event_t;

static usb_host_client_handle_t s_client;
static QueueHandle_t s_events;
static SemaphoreHandle_t s_slot_freed;
/* Guards everything below. Never held across a call that waits for the USB
 * event task, which needs it free to make progress. */
static SemaphoreHandle_t s_lock;

static slot_t s_slots[NUM_SLOTS];
static usb_device_handle_t s_device;
static bool s_present;      /* open, claimed and exported */
static bool s_gone;         /* unplugged; closed once its transfers are back */
static uint8_t s_next_addr; /* a device that arrived while the last was closing */
static usbip_session_t *s_owner;
static usbip_export_t s_export;
static usbip_interface_t s_iface_classes[MAX_INTERFACES];
static uint8_t s_mps0;
static endpoint_t s_eps[32];
static iface_t s_ifaces[MAX_INTERFACES];
static size_t s_n_ifaces;

static uint8_t *s_scratch;
static size_t s_max_urb;

static void lock(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
    xSemaphoreGive(s_lock);
}

static size_t round_up(size_t n, size_t mps) {
    return mps == 0 ? n : (n + mps - 1) / mps * mps;
}

static void post(event_kind_t kind, uint8_t arg, uint32_t gen) {
    event_t ev = {.kind = kind, .arg = arg, .gen = gen};
    /* The queue holds more than every slot and event can produce at once. */
    xQueueSend(s_events, &ev, portMAX_DELAY);
}

/* --- descriptors --------------------------------------------------------- */

static uint8_t current_alt(uint8_t number) {
    for (size_t i = 0; i < s_n_ifaces; i++) {
        if (s_ifaces[i].number == number) {
            return s_ifaces[i].alt;
        }
    }
    return 0;
}

/* Rebuilds the endpoint table for the alternate settings in use. Keeps the
 * halted flags of endpoints that survive, since a reset clears them itself. */
static void load_endpoints(const usb_config_desc_t *cd) {
    endpoint_t old[32];
    memcpy(old, s_eps, sizeof(old));
    memset(s_eps, 0, sizeof(s_eps));

    const uint8_t *p = (const uint8_t *)cd;
    size_t total = cd->wTotalLength;
    bool in_alt = false;
    uint8_t number = 0;
    for (size_t off = 0; off + 2 <= total;) {
        uint8_t len = p[off];
        if (len < 2 || off + len > total) {
            break;
        }
        if (p[off + 1] == 0x04 && len >= 9) { /* INTERFACE */
            number = p[off + 2];
            in_alt = p[off + 3] == current_alt(number);
        } else if (p[off + 1] == 0x05 && len >= 7 && in_alt) { /* ENDPOINT */
            uint8_t addr = p[off + 2];
            endpoint_t *ep = &s_eps[EP_INDEX(addr)];
            ep->present = true;
            ep->mps = (uint16_t)((p[off + 4] | (p[off + 5] << 8)) & 0x7ff);
            ep->iface = number;
            ep->halted = old[EP_INDEX(addr)].present && old[EP_INDEX(addr)].halted;
        }
        off += len;
    }
}

static void list_interfaces(const usb_config_desc_t *cd) {
    s_n_ifaces = 0;
    uint8_t n_classes = 0;
    const uint8_t *p = (const uint8_t *)cd;
    size_t total = cd->wTotalLength;
    for (size_t off = 0; off + 2 <= total;) {
        uint8_t len = p[off];
        if (len < 2 || off + len > total) {
            break;
        }
        if (p[off + 1] == 0x04 && len >= 9 && p[off + 3] == 0) {
            if (s_n_ifaces < MAX_INTERFACES) {
                s_ifaces[s_n_ifaces++] = (iface_t){.number = p[off + 2], .alt = 0};
            }
            /* The client shows these in `usbip list`. */
            if (n_classes < MAX_INTERFACES) {
                s_iface_classes[n_classes++] = (usbip_interface_t){
                    .class = p[off + 5], .subclass = p[off + 6], .protocol = p[off + 7]};
            }
        }
        off += len;
    }
    s_export.device.num_interfaces = n_classes;
}

/* --- device lifecycle (worker task only) --------------------------------- */

static void open_device(uint8_t addr) {
    usb_device_handle_t dev;
    if (usb_host_device_open(s_client, addr, &dev) != ESP_OK) {
        ESP_LOGE(TAG, "cannot open device %u", addr);
        return;
    }
    const usb_device_desc_t *dd = NULL;
    const usb_config_desc_t *cd = NULL;
    usb_device_info_t info;
    if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK ||
        usb_host_get_active_config_descriptor(dev, &cd) != ESP_OK ||
        usb_host_device_info(dev, &info) != ESP_OK) {
        ESP_LOGW(TAG, "no descriptors, the client will see an empty port");
        usb_host_device_close(s_client, dev);
        return;
    }

    lock();
    s_device = dev;
    s_mps0 = info.bMaxPacketSize0;
    memset(&s_export, 0, sizeof(s_export));
    s_export.device.busnum = 1;
    s_export.device.devnum = 2;
    s_export.device.speed = info.speed == USB_SPEED_LOW ? USBIP_SPEED_LOW : USBIP_SPEED_FULL;
    s_export.device.vendor_id = dd->idVendor;
    s_export.device.product_id = dd->idProduct;
    s_export.device.bcd_device = dd->bcdDevice;
    s_export.device.class = dd->bDeviceClass;
    s_export.device.subclass = dd->bDeviceSubClass;
    s_export.device.protocol = dd->bDeviceProtocol;
    s_export.device.configuration_value = cd->bConfigurationValue;
    s_export.device.num_configurations = dd->bNumConfigurations;
    snprintf(s_export.path, sizeof(s_export.path), "/sys/devices/esp32/usb1/1-1");
    snprintf(s_export.busid, sizeof(s_export.busid), "usb");
    list_interfaces(cd);
    s_export.interfaces = s_iface_classes;
    memset(s_eps, 0, sizeof(s_eps));
    load_endpoints(cd);
    unlock();

    /* We are the device's only driver, so every interface is ours to claim;
     * claiming them lets the client use any of them. */
    for (size_t i = 0; i < s_n_ifaces; i++) {
        esp_err_t err = usb_host_interface_claim(s_client, dev, s_ifaces[i].number, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "claim interface %u: %s", s_ifaces[i].number, esp_err_to_name(err));
        }
    }

    lock();
    s_present = true;
    unlock();
    ESP_LOGI(TAG, "device %04x:%04x, %u interface(s)", dd->idVendor, dd->idProduct,
             s_export.device.num_interfaces);
}

/* Release fails while flushed transfers still wait for the event task. */
static void release_interface(uint8_t number) {
    for (int i = 0; i < 100; i++) {
        esp_err_t err = usb_host_interface_release(s_client, s_device, number);
        if (err == ESP_OK || err == ESP_ERR_NOT_FOUND) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "interface %u would not release", number);
}

static void close_if_done(void) {
    lock();
    bool busy = false;
    for (size_t i = 0; i < NUM_SLOTS; i++) {
        busy |= s_slots[i].state != SLOT_FREE;
    }
    bool close = s_gone && !busy && s_device != NULL;
    unlock();
    if (!close) {
        return;
    }
    for (size_t i = 0; i < s_n_ifaces; i++) {
        release_interface(s_ifaces[i].number);
    }
    usb_host_device_close(s_client, s_device);
    lock();
    s_device = NULL;
    s_gone = false;
    memset(s_eps, 0, sizeof(s_eps));
    uint8_t next = s_next_addr;
    s_next_addr = 0;
    unlock();
    ESP_LOGI(TAG, "device closed");
    if (next != 0) {
        open_device(next);
    }
}

/* Bulk and interrupt URBs in the large slot move in chunks through its
 * assembly buffer; a control transfer there still fits its DMA buffer. */
static bool chunked(const slot_t *sl) {
    return sl->assembly != NULL && sl->ep_addr != 0;
}

static void free_slot_locked(slot_t *sl) {
    sl->state = SLOT_FREE;
    sl->session = NULL;
    sl->gen++;
    xSemaphoreGive(s_slot_freed);
}

static void device_gone(void) {
    lock();
    s_present = false;
    s_gone = s_device != NULL;
    if (s_owner != NULL) {
        usbip_session_abort(s_owner);
    }
    /* Parked transfers never reached usb_host; nothing will bring them back. */
    for (size_t i = 0; i < NUM_SLOTS; i++) {
        if (s_slots[i].state == SLOT_PARKED) {
            free_slot_locked(&s_slots[i]);
        }
    }
    unlock();
    ESP_LOGI(TAG, "device unplugged");
    close_if_done();
}

/* --- transfers ----------------------------------------------------------- */

static void transfer_cb(usb_transfer_t *transfer) {
    slot_t *sl = transfer->context;
    post(EV_XFER, (uint8_t)(sl - s_slots), sl->gen);
}

/* Starts the next piece of a slot's URB; called with the lock held. */
static esp_err_t start_locked(slot_t *sl) {
    usb_transfer_t *t = sl->xfer;
    t->device_handle = s_device;
    t->bEndpointAddress = sl->ep_addr;
    t->callback = transfer_cb;
    t->context = sl;
    t->flags = 0;

    if (sl->ep_addr == 0) {
        /* usb_host wants IN control lengths rounded up to the packet size, and
         * OUT ones exact. */
        t->num_bytes = (int)(SETUP_LEN + (sl->in ? round_up(sl->length, s_mps0) : sl->length));
        sl->chunk = sl->length;
        return usb_host_transfer_submit_control(s_client, t);
    }

    size_t cap = chunked(sl) ? LARGE_CHUNK : SMALL_SIZE;
    size_t left = sl->length - sl->done;
    if (sl->in) {
        /* usb_host refuses IN lengths that are not whole packets. */
        uint16_t mps = s_eps[EP_INDEX(sl->ep_addr)].mps;
        size_t want = round_up(left, mps);
        if (want > cap) {
            want = cap;
        }
        sl->chunk = want;
        t->num_bytes = (int)want;
    } else {
        size_t n = left < cap ? left : cap;
        if (chunked(sl)) {
            memcpy(t->data_buffer, sl->assembly + sl->done, n);
        }
        sl->chunk = n;
        t->num_bytes = (int)n;
        if (sl->zero_packet && sl->done + n == sl->length) {
            t->flags = USB_TRANSFER_FLAG_ZERO_PACK;
        }
    }
    return usb_host_transfer_submit(t);
}

static int32_t to_errno(usb_transfer_status_t status) {
    switch (status) {
    case USB_TRANSFER_STATUS_COMPLETED:
        return 0;
    case USB_TRANSFER_STATUS_STALL:
        return -USBIP_EPIPE;
    case USB_TRANSFER_STATUS_TIMED_OUT:
        return -USBIP_ETIMEDOUT;
    case USB_TRANSFER_STATUS_CANCELED:
        return -USBIP_ECONNRESET;
    case USB_TRANSFER_STATUS_OVERFLOW:
        return -USBIP_EOVERFLOW;
    case USB_TRANSFER_STATUS_NO_DEVICE:
        return -USBIP_ESHUTDOWN;
    default:
        return -USBIP_EPROTO;
    }
}

/* Resubmits transfers that waited out a halt; called with the lock held. */
static void resume_parked_locked(void) {
    for (size_t i = 0; i < NUM_SLOTS; i++) {
        slot_t *sl = &s_slots[i];
        if (sl->state != SLOT_PARKED) {
            continue;
        }
        endpoint_t *ep = &s_eps[EP_INDEX(sl->ep_addr)];
        if (!ep->present) {
            /* Its endpoint went away with an alternate setting. */
            if (sl->session == s_owner && s_owner != NULL) {
                usbip_session_complete(sl->session, sl->seqnum, -USBIP_ESHUTDOWN, NULL, 0);
            }
            free_slot_locked(sl);
        } else if (!ep->halted) {
            sl->state = SLOT_BUSY;
            if (start_locked(sl) != ESP_OK) {
                usbip_session_complete(sl->session, sl->seqnum, -USBIP_EPIPE, NULL, 0);
                free_slot_locked(sl);
            }
        }
    }
}

/* SET_CONFIGURATION, SET_INTERFACE and CLEAR_FEATURE(ENDPOINT_HALT) reset the
 * device's data toggles. usb_host has no call that resets ours, but a pipe
 * starts at DATA0 when it is created, so the affected interfaces are released
 * and claimed again. The Linux stub does the equivalent with usb_clear_halt()
 * and usb_set_interface(). `only` is an interface number, or -1 for all. */
static void reset_interfaces(int only) {
    uint8_t addrs[32];
    size_t n = 0;
    lock();
    for (size_t i = 0; i < 32; i++) {
        if (s_eps[i].present && (only < 0 || s_eps[i].iface == only)) {
            s_eps[i].halted = true;
            addrs[n++] = (uint8_t)((i & 0x0f) | (i >= 16 ? 0x80 : 0));
        }
    }
    usb_device_handle_t dev = s_device;
    unlock();
    if (dev == NULL) {
        return;
    }

    /* Transfers cut short here come back as cancelled and wait parked. */
    for (size_t i = 0; i < n; i++) {
        usb_host_endpoint_halt(dev, addrs[i]);
        usb_host_endpoint_flush(dev, addrs[i]);
    }
    for (size_t i = 0; i < s_n_ifaces; i++) {
        if (only >= 0 && s_ifaces[i].number != only) {
            continue;
        }
        release_interface(s_ifaces[i].number);
        esp_err_t err =
            usb_host_interface_claim(s_client, dev, s_ifaces[i].number, s_ifaces[i].alt);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "reclaim interface %u alt %u: %s", s_ifaces[i].number,
                     s_ifaces[i].alt, esp_err_to_name(err));
        }
    }

    const usb_config_desc_t *cd = NULL;
    lock();
    if (s_device == dev && usb_host_get_active_config_descriptor(dev, &cd) == ESP_OK) {
        load_endpoints(cd);
        for (size_t i = 0; i < 32; i++) {
            if (s_eps[i].present && (only < 0 || s_eps[i].iface == only)) {
                s_eps[i].halted = false;
            }
        }
        resume_parked_locked();
    }
    unlock();
}

/* A standard request that changes endpoint state on the device has to change
 * ours too, before the client hears it succeeded. */
static void after_control(const uint8_t setup[SETUP_LEN]) {
    uint8_t bm = setup[0];
    uint8_t req = setup[1];
    uint16_t value = (uint16_t)(setup[2] | (setup[3] << 8));
    uint16_t index = (uint16_t)(setup[4] | (setup[5] << 8));

    if (bm == 0x00 && req == 9) { /* SET_CONFIGURATION */
        reset_interfaces(-1);
    } else if (bm == 0x01 && req == 11) { /* SET_INTERFACE */
        uint8_t number = (uint8_t)(index & 0xff);
        lock();
        for (size_t i = 0; i < s_n_ifaces; i++) {
            if (s_ifaces[i].number == number) {
                s_ifaces[i].alt = (uint8_t)value;
            }
        }
        unlock();
        reset_interfaces(number);
    } else if (bm == 0x02 && req == 1 && value == 0) { /* CLEAR_FEATURE(ENDPOINT_HALT) */
        uint8_t addr = (uint8_t)(index & 0xff);
        lock();
        endpoint_t ep = s_eps[EP_INDEX(addr)];
        unlock();
        if (ep.present) {
            reset_interfaces(ep.iface);
        }
    }
}

static void on_transfer(uint8_t idx, uint32_t gen) {
    slot_t *sl = &s_slots[idx];

    lock();
    if (sl->gen != gen || sl->state != SLOT_BUSY) {
        unlock();
        return;
    }
    usb_transfer_t *t = sl->xfer;
    usb_transfer_status_t st = t->status;
    size_t got = t->actual_num_bytes > 0 ? (size_t)t->actual_num_bytes : 0;
    if (sl->ep_addr == 0) {
        got = got > SETUP_LEN ? got - SETUP_LEN : 0;
    }
    bool live = s_present && s_owner != NULL && sl->session == s_owner && !sl->cancelled;
    if (!live) {
        free_slot_locked(sl);
        unlock();
        close_if_done();
        return;
    }

    endpoint_t *ep = sl->ep_addr != 0 ? &s_eps[EP_INDEX(sl->ep_addr)] : NULL;
    if (st == USB_TRANSFER_STATUS_CANCELED && got == 0 && ep != NULL) {
        /* Cut short by a flush the client never asked for: another URB's
         * unlink, a stall on this endpoint, or a reset. It runs again once
         * the endpoint is usable. */
        if (ep->halted) {
            sl->state = SLOT_PARKED;
        } else if (start_locked(sl) != ESP_OK) {
            usbip_session_complete(sl->session, sl->seqnum, -USBIP_EPIPE, NULL, sl->done);
            free_slot_locked(sl);
        }
        unlock();
        return;
    }

    size_t left = sl->length - sl->done;
    size_t take = got < left ? got : left;
    if (sl->in && take > 0 && chunked(sl)) {
        memcpy(sl->assembly + sl->done, t->data_buffer, take);
    }
    sl->done += take;
    if (st == USB_TRANSFER_STATUS_COMPLETED && chunked(sl) && sl->done < sl->length &&
        got == sl->chunk) {
        if (start_locked(sl) == ESP_OK) {
            unlock();
            return;
        }
        st = USB_TRANSFER_STATUS_ERROR;
    }
    if (st == USB_TRANSFER_STATUS_STALL && ep != NULL) {
        /* usb_host halted and flushed the endpoint; it stays halted until the
         * client clears it with CLEAR_FEATURE. */
        ep->halted = true;
    }
    unlock();

    if (st == USB_TRANSFER_STATUS_COMPLETED && sl->ep_addr == 0) {
        after_control(sl->setup);
    }

    lock();
    if (sl->session == s_owner && !sl->cancelled) {
        const uint8_t *data = NULL;
        if (sl->in) {
            data = chunked(sl) ? sl->assembly
                               : t->data_buffer + (sl->ep_addr == 0 ? SETUP_LEN : 0);
        }
        usbip_session_complete(sl->session, sl->seqnum, to_errno(st), data, sl->done);
    }
    free_slot_locked(sl);
    unlock();
    close_if_done();
}

/* Abandons a transfer the client unlinked. Halting and flushing its endpoint
 * also cuts short any other transfer queued there; those run again. */
static void on_cancel(uint8_t idx, uint32_t gen) {
    lock();
    slot_t *sl = &s_slots[idx];
    bool go = sl->gen == gen && sl->state == SLOT_BUSY && sl->cancelled && sl->ep_addr != 0;
    uint8_t addr = sl->ep_addr;
    usb_device_handle_t dev = s_device;
    unlock();
    if (!go || dev == NULL) {
        return;
    }
    usb_host_endpoint_halt(dev, addr);
    usb_host_endpoint_flush(dev, addr);
    usb_host_endpoint_clear(dev, addr);
}

static _Noreturn void worker_task(void *arg) {
    (void)arg;
    for (;;) {
        event_t ev;
        xQueueReceive(s_events, &ev, portMAX_DELAY);
        switch (ev.kind) {
        case EV_NEW_DEV:
            lock();
            bool busy = s_device != NULL;
            if (busy) {
                s_next_addr = ev.arg;
            }
            unlock();
            if (!busy) {
                open_device(ev.arg);
            }
            break;
        case EV_DEV_GONE:
            device_gone();
            break;
        case EV_XFER:
            on_transfer(ev.arg, ev.gen);
            break;
        case EV_CANCEL:
            on_cancel(ev.arg, ev.gen);
            break;
        }
    }
}

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg) {
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        post(EV_NEW_DEV, msg->new_dev.address, 0);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        post(EV_DEV_GONE, 0, 0);
    }
}

/* Runs usb_host's client callbacks; everything they report is handled by the
 * worker, so this task never waits on anything but usb_host. */
static _Noreturn void usb_event_task(void *arg) {
    (void)arg;
    for (;;) {
        usb_host_client_handle_events(s_client, portMAX_DELAY);
    }
}

/* Runs usb_host's own housekeeping (device enumeration and teardown). */
static _Noreturn void usb_lib_task(void *arg) {
    (void)arg;
    for (;;) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

/* --- backend for session.c ---------------------------------------------- */

static bool backend_describe(void *ctx, usbip_export_t *out) {
    (void)ctx;
    lock();
    bool present = s_present;
    if (present) {
        *out = s_export;
        out->interfaces = s_iface_classes;
    }
    unlock();
    return present;
}

static bool backend_claim(void *ctx, usbip_session_t *s) {
    (void)ctx;
    lock();
    bool ok = s_present && s_owner == NULL;
    if (ok) {
        s_owner = s;
    }
    unlock();
    return ok;
}

static void backend_release(void *ctx, usbip_session_t *s) {
    (void)ctx;
    lock();
    if (s_owner == s) {
        s_owner = NULL;
    }
    for (size_t i = 0; i < NUM_SLOTS; i++) {
        if (s_slots[i].session == s && s_slots[i].state == SLOT_PARKED) {
            free_slot_locked(&s_slots[i]);
        }
    }
    unlock();
}

static int32_t backend_submit(void *ctx, usbip_session_t *s, const usbip_submit_t *urb,
                              const uint8_t *data) {
    (void)ctx;
    bool in = urb->direction == USBIP_DIR_IN;
    uint8_t addr = urb->ep == 0 ? 0 : (uint8_t)((urb->ep & 0x0f) | (in ? 0x80 : 0x00));
    size_t len = urb->length;

    for (;;) {
        lock();
        if (s_owner != s || !s_present) {
            unlock();
            return USBIP_SUBMIT_GONE;
        }

        bool large;
        if (addr == 0) {
            size_t need = SETUP_LEN + (in ? round_up(len, s_mps0) : len);
            if (need > SETUP_LEN + LARGE_CHUNK) {
                unlock();
                return -USBIP_EINVAL;
            }
            large = need > SETUP_LEN + SMALL_SIZE;
        } else {
            endpoint_t *ep = &s_eps[EP_INDEX(addr)];
            if (!ep->present) {
                unlock();
                return -USBIP_EPIPE;
            }
            if (len > s_max_urb) {
                unlock();
                return -USBIP_EINVAL;
            }
            large = round_up(len, ep->mps) > SMALL_SIZE;
        }

        slot_t *sl = NULL;
        if (large) {
            sl = s_slots[LARGE_SLOT].state == SLOT_FREE ? &s_slots[LARGE_SLOT] : NULL;
        } else {
            for (size_t i = 0; i < SMALL_SLOTS && sl == NULL; i++) {
                if (s_slots[i].state == SLOT_FREE) {
                    sl = &s_slots[i];
                }
            }
        }
        if (sl == NULL) {
            /* Every slot is in use, most likely by reads waiting on the
             * device. Wait for one to come back. */
            unlock();
            xSemaphoreTake(s_slot_freed, pdMS_TO_TICKS(100));
            continue;
        }

        sl->session = s;
        sl->seqnum = urb->seqnum;
        sl->ep_addr = addr;
        sl->in = in;
        sl->cancelled = false;
        sl->zero_packet = !in && (urb->flags & URB_ZERO_PACKET) != 0;
        sl->length = len;
        sl->done = 0;
        memcpy(sl->setup, urb->setup, SETUP_LEN);
        if (addr == 0) {
            memcpy(sl->xfer->data_buffer, urb->setup, SETUP_LEN);
            if (!in && len > 0) {
                memcpy(sl->xfer->data_buffer + SETUP_LEN, data, len);
            }
        } else if (!in && len > 0) {
            memcpy(chunked(sl) ? sl->assembly : sl->xfer->data_buffer, data, len);
        }

        if (addr != 0 && s_eps[EP_INDEX(addr)].halted) {
            sl->state = SLOT_PARKED;
            unlock();
            return 0;
        }
        sl->state = SLOT_BUSY;
        esp_err_t err = start_locked(sl);
        if (err != ESP_OK) {
            free_slot_locked(sl);
            unlock();
            ESP_LOGW(TAG, "submit to %#04x: %s", addr, esp_err_to_name(err));
            return -USBIP_EPIPE;
        }
        unlock();
        return 0;
    }
}

static void backend_cancel(void *ctx, usbip_session_t *s, uint32_t seqnum) {
    (void)ctx;
    lock();
    for (size_t i = 0; i < NUM_SLOTS; i++) {
        slot_t *sl = &s_slots[i];
        if (sl->state == SLOT_FREE || sl->session != s || sl->seqnum != seqnum) {
            continue;
        }
        sl->cancelled = true;
        if (sl->state == SLOT_PARKED) {
            free_slot_locked(sl);
        } else if (sl->ep_addr != 0) {
            /* Control transfers cannot be aborted in usb_host; they finish
             * quickly and their result is dropped. */
            post(EV_CANCEL, (uint8_t)i, sl->gen);
        }
        break;
    }
    unlock();
}

static const usbip_backend_t s_backend = {
    .describe = backend_describe,
    .claim = backend_claim,
    .release = backend_release,
    .submit = backend_submit,
    .cancel = backend_cancel,
};

const usbip_backend_t *usbdev_backend(void) {
    return &s_backend;
}

uint8_t *usbdev_scratch(void) {
    return s_scratch;
}

size_t usbdev_scratch_size(void) {
    return s_max_urb;
}

/* PSRAM when the board has it; a Super Mini's 2 MB holds both buffers. */
static uint8_t *alloc_big(size_t size) {
    uint8_t *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p != NULL ? p : heap_caps_malloc(size, MALLOC_CAP_8BIT);
}

esp_err_t usbdev_init(void) {
    s_lock = xSemaphoreCreateMutex();
    s_slot_freed = xSemaphoreCreateCounting(NUM_SLOTS, 0);
    s_events = xQueueCreate(4 * NUM_SLOTS + 8, sizeof(event_t));
    if (s_lock == NULL || s_slot_freed == NULL || s_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_max_urb = MAX_URB_PSRAM;
    s_scratch = heap_caps_malloc(s_max_urb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *assembly = heap_caps_malloc(s_max_urb, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_scratch == NULL || assembly == NULL) {
        heap_caps_free(s_scratch);
        heap_caps_free(assembly);
        s_max_urb = MAX_URB_INTERNAL;
        s_scratch = alloc_big(s_max_urb);
        assembly = alloc_big(s_max_urb);
    }
    if (s_scratch == NULL || assembly == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* Transfer buffers have to be DMA-capable internal RAM; usb_host
     * allocates them so. */
    for (size_t i = 0; i < NUM_SLOTS; i++) {
        size_t size = SETUP_LEN + (i == LARGE_SLOT ? LARGE_CHUNK : SMALL_SIZE);
        esp_err_t err = usb_host_transfer_alloc(size, 0, &s_slots[i].xfer);
        if (err != ESP_OK) {
            return err;
        }
        s_slots[i].assembly = i == LARGE_SLOT ? assembly : NULL;
    }

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        return err;
    }
    xTaskCreate(usb_lib_task, "usb_lib", 4096, NULL, 6, NULL);

    usb_host_client_config_t cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {.client_event_callback = client_event_cb, .callback_arg = NULL},
    };
    err = usb_host_client_register(&cfg, &s_client);
    if (err != ESP_OK) {
        return err;
    }
    xTaskCreate(worker_task, "usb_worker", 4096, NULL, 5, NULL);
    xTaskCreate(usb_event_task, "usb_events", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "USB host up, URBs up to %zu bytes", s_max_urb);
    return ESP_OK;
}
