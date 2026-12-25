#include "gadget.h"

#include <string.h>

#include "led.h"

#include "esp_heap_caps.h"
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
/* Reads ask for one packet of the device (SuperSpeed bulk endpoints send
 * 1024-byte packets) and keep several such URBs in flight. Writes gather a
 * whole full-speed transfer (mass storage sends up to 16 KiB) and forward it
 * as one URB: splitting a 16 KiB write into 512-byte URBs stalled the real
 * device, and one read URB at a time made every FAT scan take tens of
 * seconds. */
#define IN_CHUNK 1024
#define OUT_CHUNK 16384
/* Bulk IN URBs in flight per endpoint: one packet per URB is the only size
 * that is safe, so the round trip is hidden by keeping several in flight.
 * Enough for a 16 KiB read and its status: macOS gives up on mounting a volume
 * after 20 seconds, and spends them reading the whole FAT. */
#define IN_SLOTS 24
/* Slots handed to the host in one transfer. */
#define SEND_SLOTS 8
/* OUT URBs in flight per endpoint before the host is made to wait (NAK). */
#define MAX_OUT_INFLIGHT 2
/* Tag of a control transfer; endpoint tags carry endpoint, slot and generation. */
#define TAG_CONTROL 0xffffffffu
#define CONTROL_TIMEOUT_MS 5000
/* A partial write is sent on once the host has been quiet for a while. A
 * 120 KiB full-speed transfer takes about 100 ms of back-to-back packets, so
 * a shorter timeout fires in the middle, cuts the data phase into tiny URBs
 * and stalls the device. This is also the worker's wait: at least one tick,
 * because in milliseconds it can round to zero and the worker would spin. */
#define OUT_FLUSH_TICKS 3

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
    uint8_t slot;
    uint16_t len;
    int32_t status;
    uint32_t gen;
} gadget_event_t;

typedef struct {
    bool used;
    bool replied;
    uint16_t len;
    int32_t status;
} in_slot_t;

typedef struct {
    /* Bumped when the endpoint is reset or a halt is cleared: replies to URBs
     * submitted before it belong to an abandoned transfer and are dropped. */
    uint32_t gen;
    /* IN: URBs in flight to the device, delivered to the host in order. */
    uint8_t in_head;
    uint8_t in_tail;
    uint8_t in_count;
    bool sending;
    bool zlp_after;
    uint32_t bot_left; /* mass storage: what is left of the command's data */
    bool retry;
    bool in_discard;
    TickType_t retry_at;
    /* The UDC moves these with DMA, which wants a word boundary: a buffer two
     * bytes off makes every packet the host sends arrive two bytes late, and a
     * mass-storage command block then starts with a corrupt signature. */
    uint8_t *in_bufs; /* IN_SLOTS * IN_CHUNK, each slot IN_CHUNK bytes */
    uint8_t *in_send; /* SEND_SLOTS * IN_CHUNK, batched host transfer */
    uint8_t send_slots; /* slots gathered into the current host transfer */
    in_slot_t in_slots[IN_SLOTS];
    /* OUT: host packets gathered into one URB. */
    bool armed;
    bool direct; /* armed for a known length, not for one packet */
    uint8_t inflight;
    uint8_t out_seq;
    uint16_t acc_len;
    uint8_t *acc;
    TickType_t last_packet;
    bool halted;
    volatile bool paused; /* nothing goes to the device until the reset is done */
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
/* Protects an endpoint's generation and slot buffers between the reader task
 * (copying a reply) and the worker (abandoning the pipeline on reset). */
static SemaphoreHandle_t s_gen_lock;
static volatile bool s_active;

/* Whether the class driver should be part of the TinyUSB device. It must be 0
 * while the console's own CDC device owns the port: a registered driver gets
 * its reset and open callbacks from any device, and ours has no queue then. */
static volatile bool s_driver_wanted;
static TaskHandle_t s_worker;
/* Set once the host's configuration has been passed on to the real device. */
static bool s_config_forwarded;
static bool forward_control(bool in, uint16_t len);

/* A control transfer forwarded from the TinyUSB task, which waits for it. */
static SemaphoreHandle_t s_ctrl_done;
/* The worker is through with an EV_CLEAR. */
static SemaphoreHandle_t s_clear_done;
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

static void post_reply(uint8_t idx, uint8_t slot, uint16_t len, int32_t status, uint32_t gen) {
    if (s_events == NULL) {
        return;
    }
    gadget_event_t ev = {.kind = EV_REPLY, .idx = idx, .slot = slot, .len = len, .status = status,
                         .gen = gen};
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
    uint8_t idx = (uint8_t)(tag & 0xffu);
    uint8_t slot = (uint8_t)((tag >> 8) & 0x3fu);
    uint32_t gen = tag >> 14;
    if (idx >= s_endpoint_count) {
        return;
    }
    if (is_in((int)idx)) {
        size_t n = len < IN_CHUNK ? len : IN_CHUNK;
        xSemaphoreTake(s_gen_lock, portMAX_DELAY);
        bool current = gen == s_eps[idx].gen && slot < IN_SLOTS;
        if (current && data != NULL && n > 0) {
            memcpy(s_eps[idx].in_bufs + (size_t)slot * IN_CHUNK, data, n);
        }
        xSemaphoreGive(s_gen_lock);
        if (!current) {
            return; /* stale reply from before a reset */
        }
        post_reply(idx, slot, (uint16_t)n, status, gen);
        return;
    }
    post_reply(idx, 0, (uint16_t)len, status, gen);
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
    /* Never more than one packet of the device: asking for more than it has
     * left hangs the URB when the remainder is an exact multiple of its max
     * packet (it sends full packets, no short one, and waits). */
    size_t n = mps < 512 ? 512 : mps;
    return n > IN_CHUNK ? IN_CHUNK : n;
}

static uint32_t endpoint_tag(int idx, uint8_t slot, uint32_t gen) {
    return (uint32_t)idx | ((uint32_t)slot << 8) | ((gen & 0x3ffffu) << 14);
}

static uint8_t in_depth(int idx) {
    return s_endpoints[idx].type == USB_XFER_BULK ? IN_SLOTS : 1;
}

/* Fill the IN pipeline up to its depth. One report per URB for interrupt
 * endpoints; bulk endpoints keep several packets in flight to hide the
 * round trip across the network. */
static void in_submit(int idx) {
    ep_state_t *ep = &s_eps[idx];
    if (ep->halted || ep->retry || ep->in_discard || ep->paused) {
        return;
    }
    uint32_t tags[IN_SLOTS];
    size_t n = 0;
    uint8_t depth = in_depth(idx);
    while (ep->in_count + n < depth) {
        uint8_t slot = (uint8_t)((ep->in_tail + n) % IN_SLOTS);
        if (ep->in_slots[slot].used) {
            break;
        }
        tags[n++] = endpoint_tag(idx, slot, ep->gen);
    }
    if (n == 0) {
        return;
    }
    usbip_submit_t urb = build_urb(idx, true, in_request(idx));
    int sent = usbip_mirror_submit_reads(s_mirror, &urb, tags, n);
    for (int i = 0; i < sent; i++) {
        ep->in_slots[ep->in_tail] = (in_slot_t){.used = true};
        ep->in_tail = (uint8_t)((ep->in_tail + 1) % IN_SLOTS);
        ep->in_count++;
    }
}

static bool usb_xfer(int idx, uint8_t *buf, uint16_t len) {
    uint8_t addr = s_endpoints[idx].mirror;
    return usbd_edpt_claim(s_rhport, addr) && usbd_edpt_xfer(s_rhport, addr, buf, len, false);
}

/* Clearing a halt leaves a transfer that was already armed in the port, where
 * it would swallow the start of the next one. Only a stall takes it out. */
static void usb_abort(int idx) {
    uint8_t addr = s_endpoints[idx].mirror;
    usbd_edpt_stall(s_rhport, addr);
    usbd_edpt_clear_stall(s_rhport, addr);
    usbd_edpt_release(s_rhport, addr);
}

static void arm_out(int idx) {
    ep_state_t *ep = &s_eps[idx];
    if (ep->armed || ep->halted || ep->inflight >= MAX_OUT_INFLIGHT) {
        return;
    }
    uint16_t len = s_endpoints[idx].max_packet;
    ep->direct = ep->bot_left > 0;
    if (ep->direct) {
        len = (uint16_t)(ep->bot_left < OUT_CHUNK ? ep->bot_left : OUT_CHUNK);
    }
    if (usb_xfer(idx, ep->acc + ep->acc_len, len)) {
        ep->armed = true;
    }
}

static void flush_out(int idx) {
    ep_state_t *ep = &s_eps[idx];
    if (ep->acc_len == 0 || ep->inflight >= MAX_OUT_INFLIGHT || ep->paused) {
        return;
    }
    usbip_submit_t urb = build_urb(idx, false, ep->acc_len);
    uint32_t tag = endpoint_tag(idx, ep->out_seq & 0x3fu, ep->gen);
    if (usbip_mirror_submit(s_mirror, &urb, ep->acc, ep->acc_len, tag) == 0) {
        ep->inflight++;
        ep->out_seq++;
    }
    ep->acc_len = 0;
}

/* A mass-storage command says how much data follows it. For a read, that tells
 * a short answer from a complete one in in_deliver(); for a write, where the
 * data ends, so that it is never cut in two by a pause. */
static void note_bot_command(int idx, const uint8_t *packet, uint16_t len) {
    uint32_t left = 0;
    uint32_t out_left = 0;
    if (!s_endpoints[idx].bulk_only || !usb_bot_command(packet, len, &left, &out_left)) {
        return;
    }
    s_eps[idx].bot_left = out_left;
    for (size_t i = 0; i < s_endpoint_count; i++) {
        if (is_in((int)i) && s_endpoints[i].bulk_only &&
            s_endpoints[i].interface == s_endpoints[idx].interface) {
            s_eps[i].bot_left = left;
        }
    }
}

/* A packet from the host. A full-speed device takes each full packet as it
 * comes. A high-speed one would take a 64-byte URB as a short packet, the end
 * of the transfer, so packets are gathered until a short one, a full
 * OUT_CHUNK, or a pause. */
static void on_out(int idx, uint16_t len) {
    ep_state_t *ep = &s_eps[idx];
    ep->armed = false;
    if (ep->direct) {
        ep->direct = false;
        uint32_t asked = ep->bot_left < OUT_CHUNK ? ep->bot_left : OUT_CHUNK;
        ep->bot_left = len < asked ? 0 : ep->bot_left - len;
        ep->acc_len = len;
        flush_out(idx);
        arm_out(idx);
        return;
    }
    if (len > PACKET_MAX) {
        len = PACKET_MAX;
    }
    if (ep->acc_len == 0) {
        note_bot_command(idx, ep->acc, len);
    }
    ep->acc_len = (uint16_t)(ep->acc_len + len);
    ep->last_packet = xTaskGetTickCount();
    bool short_packet = len < s_endpoints[idx].max_packet;
    if (short_packet || ep->acc_len + PACKET_MAX > OUT_CHUNK ||
        s_endpoints[idx].remote_max_packet <= s_endpoints[idx].max_packet) {
        flush_out(idx);
    }
    arm_out(idx);
}

static void on_out_reply(int idx, int32_t status) {
    ep_state_t *ep = &s_eps[idx];
    uint8_t addr = s_endpoints[idx].mirror;
    if (status != 0) {
        ESP_LOGW(TAG, "write to %02x failed: %d", s_endpoints[idx].remote, (int)status);
    }
    if (ep->inflight > 0) {
        ep->inflight--;
    }
    if (status == -USBIP_EPIPE) {
        ep->halted = true;
        usbd_edpt_stall(s_rhport, addr);
    }
    arm_out(idx);
}

/* Hand the replied slots to the host in submission order, one TinyUSB
 * transfer at a time. Slots that ended in an error or belong to an abandoned
 * pipeline are dropped so the ring always drains. */
static void in_deliver(int idx) {
    ep_state_t *ep = &s_eps[idx];
    while (!ep->sending && ep->in_count > 0) {
        uint8_t slot = ep->in_head;
        in_slot_t *s = &ep->in_slots[slot];
        if (!s->used || !s->replied) {
            break;
        }
        if (ep->halted || ep->in_discard) {
            /* drop this slot */
        } else if (s->status == -USBIP_EPIPE) {
            ep->halted = true;
            usbd_edpt_stall(s_rhport, s_endpoints[idx].mirror);
            ep->in_discard = true;
        } else if (s->status != 0) {
            /* Tried again shortly from the tick, so a device that keeps
             * failing does not get hammered. */
            ESP_LOGW(TAG, "read on %02x failed: %d", s_endpoints[idx].remote, (int)s->status);
            ep->retry = true;
            ep->retry_at = xTaskGetTickCount() + pdMS_TO_TICKS(100);
            ep->in_discard = true;
        } else {
            /* Our packets are 64 bytes. A transfer that the device ended
             * short, on a multiple of 64, looks unfinished to the host unless
             * a zero-length packet follows; one that came back empty is that
             * packet. Mass storage announces its lengths, so there the packet
             * is only sent when the host is really still waiting. */
            size_t want = in_request(idx);
            uint16_t mps = s_endpoints[idx].max_packet;
            uint8_t n = 1;
            size_t total = s->len;
            memcpy(ep->in_send, ep->in_bufs + (size_t)slot * IN_CHUNK, s->len);
            /* Consecutive full packets are one continuous stream for the
             * host; batching them avoids one full-speed handoff per KiB. A
             * short reply is a USB transfer boundary and stays on its own. */
            if (s_endpoints[idx].type == USB_XFER_BULK && s->len == want) {
                while (n < SEND_SLOTS && n < ep->in_count) {
                    uint8_t k = (uint8_t)((slot + n) % IN_SLOTS);
                    in_slot_t *nk = &ep->in_slots[k];
                    if (!nk->used || !nk->replied || nk->status != 0 || nk->len != want) {
                        break;
                    }
                    memcpy(ep->in_send + total, ep->in_bufs + (size_t)k * IN_CHUNK, nk->len);
                    total += nk->len;
                    n++;
                }
            }
            ep->zlp_after = s->len > 0 && s->len < want && mps != 0 && s->len % mps == 0 &&
                            s_endpoints[idx].type == USB_XFER_BULK;
            if (s_endpoints[idx].bulk_only) {
                bool waiting = usb_bot_needs_zlp(&ep->bot_left, total, mps);
                ep->zlp_after = ep->zlp_after && waiting;
            }
            ep->send_slots = n;
            if (usb_xfer(idx, ep->in_send, (uint16_t)total)) {
                ep->sending = true;
                return; /* slots released in on_in_done */
            }
            ESP_LOGW(TAG, "cannot hand %u bytes to the host on %02x", (unsigned)total,
                     s_endpoints[idx].mirror);
            for (uint8_t k = 0; k < n; k++) {
                uint8_t si = (uint8_t)((slot + k) % IN_SLOTS);
                ep->in_slots[si].used = false;
                ep->in_slots[si].replied = false;
                ep->in_head = (uint8_t)((si + 1) % IN_SLOTS);
                ep->in_count--;
            }
            ep->send_slots = 0;
            continue;
        }
        s->used = false;
        s->replied = false;
        ep->in_head = (uint8_t)((slot + 1) % IN_SLOTS);
        ep->in_count--;
    }
    if (ep->in_count == 0 && ep->in_discard && !ep->halted) {
        ep->in_discard = false;
    }
    in_submit(idx);
}

static void on_in_done(int idx) {
    ep_state_t *ep = &s_eps[idx];
    ep->sending = false;
    if (ep->zlp_after) {
        ep->zlp_after = false;
        if (usb_xfer(idx, ep->in_send, 0)) {
            ep->sending = true;
            return;
        }
    }
    for (uint8_t k = 0; k < ep->send_slots && ep->in_count > 0; k++) {
        in_slot_t *s = &ep->in_slots[ep->in_head];
        if (!s->used || !s->replied) {
            break;
        }
        s->used = false;
        s->replied = false;
        ep->in_head = (uint8_t)((ep->in_head + 1) % IN_SLOTS);
        ep->in_count--;
    }
    ep->send_slots = 0;
    if (ep->in_count == 0 && ep->in_discard && !ep->halted) {
        ep->in_discard = false;
    }
    /* The host first: asking the device for more goes out over Wi-Fi, and the
     * USB port would sit idle until it has. */
    in_deliver(idx);
    in_submit(idx);
}

static void endpoint_reset(int idx) {
    ep_state_t *ep = &s_eps[idx];
    /* What is still queued at the device would take the next transfer's data,
     * or reach it in the middle of something else. */
    usbip_mirror_cancel(s_mirror, (uint32_t)idx, 0xff);
    xSemaphoreTake(s_gen_lock, portMAX_DELAY);
    ep->gen++;
    xSemaphoreGive(s_gen_lock);
    ep->in_head = 0;
    ep->in_tail = 0;
    ep->in_count = 0;
    memset(ep->in_slots, 0, sizeof(ep->in_slots));
    ep->sending = false;
    ep->zlp_after = false;
    ep->bot_left = 0;
    ep->send_slots = 0;
    ep->retry = false;
    ep->in_discard = false;
    ep->armed = false;
    ep->direct = false;
    ep->inflight = 0;
    ep->acc_len = 0;
    ep->halted = false;
    ep->paused = false;
}

static void on_start(void) {
    for (size_t i = 0; i < s_endpoint_count; i++) {
        endpoint_reset((int)i);
        if (is_in((int)i)) {
            in_submit((int)i);
        } else {
            /* A bus reset does not take back what was armed before it, and the
             * port would keep its old length with the new address. */
            usb_abort((int)i);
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
            endpoint_reset((int)i);
        }
        break;
    case EV_OUT:
        on_out(idx, ev->len);
        break;
    case EV_IN_DONE:
        on_in_done(idx);
        break;
    case EV_REPLY:
        if (ev->gen == s_eps[idx].gen) {
            if (is_in(idx)) {
                if (ev->slot < IN_SLOTS) {
                    in_slot_t *s = &s_eps[idx].in_slots[ev->slot];
                    if (s->used && !s->replied) {
                        s->replied = true;
                        s->len = ev->len;
                        s->status = ev->status;
                        in_deliver(idx);
                    }
                }
            } else {
                on_out_reply(idx, ev->status);
            }
        }
        break;
    case EV_CLEAR:
        if (s_eps[idx].sending || s_eps[idx].armed) {
            usb_abort(idx);
        }
        endpoint_reset(idx);
        if (is_in(idx)) {
            in_submit(idx);
        } else {
            arm_out(idx);
        }
        xSemaphoreGive(s_clear_done);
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
                /* An empty queue is what makes it a pause: with packets still
                 * waiting there, it is this task that was busy. */
                if (!got && ep->acc_len > 0 && now - ep->last_packet >= OUT_FLUSH_TICKS) {
                    flush_out((int)i);
                    arm_out((int)i);
                }
                if (ep->retry && (int32_t)(now - ep->retry_at) >= 0) {
                    ep->retry = false;
                    if (is_in((int)i)) {
                        in_submit((int)i);
                    }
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
    s_config_forwarded = false;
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

    /* The host's SET_CONFIGURATION stops at our gadget; the real device never
     * sees it. The server may have handed us a device that was never
     * configured (its own driver was unbound first), and without this its
     * endpoints do not exist and every submit is rejected. Pass it on once. */
    if (!s_config_forwarded) {
        s_config_forwarded = true;
        memset(s_ctrl_setup, 0, sizeof(s_ctrl_setup));
        s_ctrl_setup[0] = 0x00;          /* host-to-device, standard, device */
        s_ctrl_setup[1] = 0x09;          /* SET_CONFIGURATION */
        s_ctrl_setup[2] = s_config[5];   /* bConfigurationValue */
        if (!forward_control(false, 0)) {
            ESP_LOGW(TAG, "SET_CONFIGURATION %u failed on the device", s_config[5]);
        }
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

/* Linux will not reset an endpoint that still has URBs queued ("EP not empty,
 * refuse reset"), and then it and the device disagree on the sequence from
 * there on. So they go first, and the server has to confirm it. */
static void cancel_pending(int idx) {
    s_eps[idx].paused = true;
    TickType_t start = xTaskGetTickCount();
    while (usbip_mirror_cancel(s_mirror, (uint32_t)idx, 0xff) > 0) {
        if (xTaskGetTickCount() - start > pdMS_TO_TICKS(1000)) {
            ESP_LOGW(TAG, "transfers on %02x were not cancelled", s_endpoints[idx].remote);
            break;
        }
        vTaskDelay(1);
    }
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
                int idx = endpoint_index((uint8_t)(request->wIndex & 0xff));
                if (idx >= 0) {
                    cancel_pending(idx);
                }
                setup_bytes(request);
                forward_control(false, 0);
                if (idx >= 0) {
                    /* The host is answered when this returns, and sends its
                     * next command at once. */
                    xSemaphoreTake(s_clear_done, 0);
                    post(EV_CLEAR, (uint8_t)idx, 0, 0);
                    xSemaphoreTake(s_clear_done, pdMS_TO_TICKS(1000));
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

/* Endpoint buffers are heap-allocated per endpoint: at 16 KiB each, statically
 * reserving one for each of the eight possible endpoints would not fit. */
static void free_endpoint_buffers(void) {
    for (size_t i = 0; i < GADGET_MAX_ENDPOINTS; i++) {
        if (s_eps[i].in_bufs != NULL) {
            heap_caps_free(s_eps[i].in_bufs);
            s_eps[i].in_bufs = NULL;
        }
        if (s_eps[i].in_send != NULL) {
            heap_caps_free(s_eps[i].in_send);
            s_eps[i].in_send = NULL;
        }
        if (s_eps[i].acc != NULL) {
            heap_caps_free(s_eps[i].acc);
            s_eps[i].acc = NULL;
        }
    }
}

static esp_err_t alloc_endpoint_buffers(void) {
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    for (size_t i = 0; i < s_endpoint_count; i++) {
        if ((s_endpoints[i].mirror & 0x80u) != 0) {
            /* Only the CPU touches this one, so it can live in PSRAM. */
            s_eps[i].in_bufs = heap_caps_malloc_prefer((size_t)IN_SLOTS * IN_CHUNK, 2,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            s_eps[i].in_send = heap_caps_aligned_alloc(4, (size_t)SEND_SLOTS * IN_CHUNK, caps);
            if (s_eps[i].in_bufs == NULL || s_eps[i].in_send == NULL) {
                return ESP_ERR_NO_MEM;
            }
        } else {
            s_eps[i].acc = heap_caps_aligned_alloc(4, OUT_CHUNK, caps);
            if (s_eps[i].acc == NULL) {
                return ESP_ERR_NO_MEM;
            }
        }
    }
    return ESP_OK;
}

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
    free_endpoint_buffers();
    memcpy(s_endpoints, endpoints, n_endpoints * sizeof(*endpoints));
    s_endpoint_count = n_endpoints;
    esp_err_t buf_err = alloc_endpoint_buffers();
    if (buf_err != ESP_OK) {
        free_endpoint_buffers();
        s_endpoint_count = 0;
        return buf_err;
    }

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
        s_events = xQueueCreate(128, sizeof(gadget_event_t));
        s_usb_lock = xSemaphoreCreateMutex();
        s_gen_lock = xSemaphoreCreateMutex();
        s_ctrl_done = xSemaphoreCreateBinary();
        s_clear_done = xSemaphoreCreateBinary();
        if (s_events == NULL || s_usb_lock == NULL || s_gen_lock == NULL ||
            s_ctrl_done == NULL || s_clear_done == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_installed) {
        return ESP_OK;
    }

    s_mirror = mirror;
    s_config_forwarded = false;
    mirror->hooks.complete = on_complete;
    mirror->hooks.unlinked = NULL;
    mirror->hooks.ctx = NULL;

    /* Events queued for the previous device mean nothing now. */
    gadget_event_t drop;
    while (xQueueReceive(s_events, &drop, 0) == pdTRUE) {
    }
    for (size_t i = 0; i < GADGET_MAX_ENDPOINTS; i++) {
        uint8_t *in_bufs = s_eps[i].in_bufs;
        uint8_t *in_send = s_eps[i].in_send;
        uint8_t *acc = s_eps[i].acc;
        memset(&s_eps[i], 0, sizeof(s_eps[i]));
        s_eps[i].in_bufs = in_bufs;
        s_eps[i].in_send = in_send;
        s_eps[i].acc = acc;
    }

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
