#include "session.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include "esp_log.h"
#define LOG_INFO(fmt, ...) ESP_LOGI("usbip", fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...) ESP_LOGW("usbip", fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) ESP_LOGE("usbip", fmt, ##__VA_ARGS__)
#else
#include <stdio.h>
#define LOG_INFO(fmt, ...) fprintf(stderr, "usbip: " fmt "\n", ##__VA_ARGS__)
#define LOG_WARN(fmt, ...) fprintf(stderr, "usbip: " fmt "\n", ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) fprintf(stderr, "usbip: " fmt "\n", ##__VA_ARGS__)
#endif

static int read_op_header(usbip_session_t *s, uint8_t header[USBIP_OP_HEADER_LEN]) {
    if (s->io.read_full(s->io.ctx, header, USBIP_OP_HEADER_LEN) != 0) {
        return -1;
    }
    if (!usbip_op_version_ok(header)) {
        LOG_WARN("peer speaks USB/IP %#06x, expected %#06x",
                 usbip_get_u16(header), USBIP_VERSION);
        return -1;
    }
    return 0;
}

/* farplug's own device description: the client uses it for labels and to show
 * what a busid actually is. Stock peers never ask. */
static void handle_info(usbip_session_t *s) {
    static uint8_t reply[USBIP_OP_HEADER_LEN + 4 + 256];
    usbip_export_t device;
    memset(&device, 0, sizeof(device));

    char json[224];
    int n;
    if (s->backend->describe(s->backend_ctx, &device)) {
        n = snprintf(json, sizeof(json),
                     "{\"version\":\"esp32\",\"devices\":[{\"id\":\"%s\","
                     "\"description\":\"%04x:%04x\"}]}",
                     s->busid, device.device.vendor_id, device.device.product_id);
    } else {
        n = snprintf(json, sizeof(json), "{\"version\":\"esp32\",\"devices\":[]}");
    }
    if (n <= 0) {
        return;
    }
    size_t len = usbip_encode_info(reply, sizeof(reply), json, (size_t)n);
    if (len > 0) {
        s->io.write_full(s->io.ctx, reply, len);
    }
}

static void handle_devlist(usbip_session_t *s) {
    static uint8_t reply[USBIP_OP_HEADER_LEN + 4 + USBIP_DEVICE_LEN + 4 * 8];
    usbip_export_t device;
    size_t count = 0;

    memset(&device, 0, sizeof(device));
    if (s->backend->describe(s->backend_ctx, &device)) {
        count = 1;
    }
    size_t len = usbip_encode_devlist(reply, sizeof(reply), &device, count);
    if (len == 0) {
        /* Unreachable: the reply buffer fits one device plus its interfaces. */
        return;
    }
    LOG_INFO("device list: %zu device(s)", count);
    s->io.write_full(s->io.ctx, reply, len);
}

/* --- data phase ---------------------------------------------------------- */

static usbip_inflight_t *find_inflight(usbip_session_t *s, uint32_t seqnum) {
    for (size_t i = 0; i < USBIP_SESSION_MAX_INFLIGHT; i++) {
        if (s->inflight[i].used && s->inflight[i].seqnum == seqnum) {
            return &s->inflight[i];
        }
    }
    return NULL;
}

/* Writes one reply; the caller holds the io lock. A failed write ends the
 * session, since the stream can no longer be trusted. */
static void write_locked(usbip_session_t *s, const void *buf, size_t len) {
    if (atomic_load(&s->aborted)) {
        return;
    }
    if (s->io.write_full(s->io.ctx, buf, len) != 0) {
        atomic_store(&s->aborted, true);
        if (s->io.shutdown != NULL) {
            s->io.shutdown(s->io.ctx);
        }
    }
}

static void reply_submit(usbip_session_t *s, uint32_t seqnum, int32_t status) {
    uint8_t reply[USBIP_CMD_HEADER_LEN];
    usbip_encode_ret_submit(reply, sizeof(reply), seqnum, status, false, NULL, 0);
    usbip_io_lock(&s->io);
    write_locked(s, reply, sizeof(reply));
    usbip_io_unlock(&s->io);
}

void usbip_session_complete(usbip_session_t *s, uint32_t seqnum, int32_t status,
                            const uint8_t *data, size_t actual) {
    usbip_io_lock(&s->io);
    usbip_inflight_t *f = find_inflight(s, seqnum);
    if (f == NULL) {
        usbip_io_unlock(&s->io);
        return;
    }
    bool in = f->in;
    bool unlinked = f->unlinked;
    f->used = false;
    if (!unlinked) {
        /* Header and payload go out separately: the payload already lives in
         * the backend's buffer. A stalled read still reports what arrived
         * before the stall, as the Linux stub does. */
        uint8_t reply[USBIP_CMD_HEADER_LEN];
        usbip_encode_ret_submit(reply, sizeof(reply), seqnum, status, false, NULL, actual);
        write_locked(s, reply, sizeof(reply));
        if (in && actual > 0) {
            write_locked(s, data, actual);
        }
    }
    usbip_io_unlock(&s->io);
}

void usbip_session_abort(usbip_session_t *s) {
    atomic_store(&s->aborted, true);
    if (s->io.shutdown != NULL) {
        s->io.shutdown(s->io.ctx);
    }
}

/* An OUT payload that will not be used still has to leave the socket, or the
 * next header is read from the middle of it. */
static int drain(usbip_session_t *s, size_t len) {
    uint8_t sink[256];
    while (len > 0) {
        size_t n = len < sizeof(sink) ? len : sizeof(sink);
        if (s->io.read_full(s->io.ctx, sink, n) != 0) {
            return -1;
        }
        len -= n;
    }
    return 0;
}

/* Returns 0 to keep going, -1 when the session is over. */
static int handle_submit(usbip_session_t *s, const uint8_t header[USBIP_CMD_HEADER_LEN]) {
    usbip_submit_t urb;
    usbip_decode_submit(header, &urb);
    bool in = urb.direction == USBIP_DIR_IN;
    size_t len = urb.length;

    if (urb.number_of_packets != 0 && urb.number_of_packets != USBIP_NOP_NON_ISO) {
        /* The ESP32 server has no isochronous path in usb_host yet (issue
         * #43). Saying so is better than answering as if it worked. */
        LOG_WARN("isochronous URB refused");
        if (!in && drain(s, len) != 0) {
            return -1;
        }
        reply_submit(s, urb.seqnum, -USBIP_EOPNOTSUPP);
        return 0;
    }
    if (len > s->max_transfer) {
        LOG_WARN("URB of %zu bytes exceeds the %zu-byte buffer", len, s->max_transfer);
        if (!in && drain(s, len) != 0) {
            return -1;
        }
        reply_submit(s, urb.seqnum, -USBIP_EINVAL);
        return 0;
    }
    if (!in && len > 0 && s->io.read_full(s->io.ctx, s->scratch, len) != 0) {
        return -1;
    }

    /* Recorded before the backend sees the URB: it may finish at once, on
     * another task, and its reply needs the record. */
    usbip_io_lock(&s->io);
    usbip_inflight_t *f = NULL;
    for (size_t i = 0; i < USBIP_SESSION_MAX_INFLIGHT; i++) {
        if (!s->inflight[i].used) {
            f = &s->inflight[i];
            break;
        }
    }
    if (f != NULL) {
        *f = (usbip_inflight_t){.seqnum = urb.seqnum, .used = true, .in = in};
    }
    usbip_io_unlock(&s->io);
    if (f == NULL) {
        LOG_WARN("more than %d URBs in flight", USBIP_SESSION_MAX_INFLIGHT);
        reply_submit(s, urb.seqnum, -USBIP_ENOMEM);
        return 0;
    }

    int32_t rc = s->backend->submit(s->backend_ctx, s, &urb, in ? NULL : s->scratch);
    if (rc == 0) {
        return 0;
    }

    usbip_io_lock(&s->io);
    f = find_inflight(s, urb.seqnum);
    if (f != NULL) {
        f->used = false;
    }
    usbip_io_unlock(&s->io);
    if (rc == USBIP_SUBMIT_GONE) {
        LOG_WARN("device went away mid-session");
        return -1;
    }
    reply_submit(s, urb.seqnum, rc);
    return 0;
}

/* Cancels a URB the way the Linux stub does: if it is still running, the client
 * gets ECONNRESET and never a RET_SUBMIT for it; if its reply already went out,
 * the unlink is answered with 0. Either way the reply carries the unlink's own
 * seqnum, which is what the client matches on. */
static void handle_unlink(usbip_session_t *s, const uint8_t header[USBIP_CMD_HEADER_LEN]) {
    uint32_t seqnum = usbip_get_u32(header + 4);
    /* The victim's seqnum sits where a submit keeps transfer_flags. */
    uint32_t victim = usbip_get_u32(header + 20);

    uint8_t reply[USBIP_CMD_HEADER_LEN];
    usbip_io_lock(&s->io);
    usbip_inflight_t *f = find_inflight(s, victim);
    bool cancel = f != NULL && !f->unlinked;
    if (cancel) {
        f->unlinked = true;
    }
    usbip_encode_ret_unlink(reply, sizeof(reply), seqnum, cancel ? -USBIP_ECONNRESET : 0);
    write_locked(s, reply, sizeof(reply));
    usbip_io_unlock(&s->io);

    if (cancel) {
        s->backend->cancel(s->backend_ctx, s, victim);
    }
}

static int handle_data_phase(usbip_session_t *s) {
    uint8_t header[USBIP_CMD_HEADER_LEN];
    for (;;) {
        if (atomic_load(&s->aborted) || s->io.read_full(s->io.ctx, header, sizeof(header)) != 0) {
            LOG_INFO("%s", atomic_load(&s->aborted) ? "session ended by the device" : "client disconnected");
            return 0;
        }
        uint32_t command = usbip_get_u32(header);
        if (command == CMD_SUBMIT) {
            if (handle_submit(s, header) != 0) {
                return 0;
            }
        } else if (command == CMD_UNLINK) {
            handle_unlink(s, header);
        } else {
            LOG_WARN("unexpected data-phase command %" PRIu32, command);
            return -1;
        }
    }
}

/* Everything still running belongs to a client that is gone. */
static void end_data_phase(usbip_session_t *s) {
    uint32_t pending[USBIP_SESSION_MAX_INFLIGHT];
    size_t n = 0;
    usbip_io_lock(&s->io);
    for (size_t i = 0; i < USBIP_SESSION_MAX_INFLIGHT; i++) {
        if (s->inflight[i].used && !s->inflight[i].unlinked) {
            s->inflight[i].unlinked = true;
            pending[n++] = s->inflight[i].seqnum;
        }
    }
    usbip_io_unlock(&s->io);
    for (size_t i = 0; i < n; i++) {
        s->backend->cancel(s->backend_ctx, s, pending[i]);
    }
    s->backend->release(s->backend_ctx, s);
}

static int wait_for_import(usbip_session_t *s) {
    uint8_t busid[USBIP_BUSID_LEN];
    if (s->io.read_full(s->io.ctx, busid, sizeof(busid)) != 0) {
        return -1;
    }
    busid[USBIP_BUSID_LEN - 1] = 0;

    usbip_export_t device;
    memset(&device, 0, sizeof(device));
    bool present = s->backend->describe(s->backend_ctx, &device);

    uint32_t status;
    if (!present) {
        status = USBIP_STATUS_NO_DEVICE;
        LOG_INFO("import of \"%s\": nothing plugged in", busid);
    } else if (strcmp((const char *)busid, s->busid) != 0) {
        status = USBIP_STATUS_NO_DEVICE;
        LOG_INFO("import of \"%s\": this server only exports \"%s\"", busid, s->busid);
    } else if (!s->backend->claim(s->backend_ctx, s)) {
        status = USBIP_STATUS_DEVICE_BUSY;
        LOG_INFO("import of \"%s\": attached by another client", busid);
    } else {
        status = USBIP_STATUS_OK;
        LOG_INFO("import of \"%s\": %04x:%04x", busid, device.device.vendor_id,
                 device.device.product_id);
    }

    uint8_t reply[USBIP_OP_HEADER_LEN + USBIP_DEVICE_LEN];
    size_t len = usbip_encode_import(reply, sizeof(reply), &device, status);
    if (s->io.write_full(s->io.ctx, reply, len) != 0) {
        if (status == USBIP_STATUS_OK) {
            s->backend->release(s->backend_ctx, s);
        }
        return -1;
    }
    return status == USBIP_STATUS_OK ? 1 : 0;
}

int usbip_serve(usbip_session_t *s) {
    memset(s->inflight, 0, sizeof(s->inflight));
    atomic_store(&s->aborted, false);

    uint8_t header[USBIP_OP_HEADER_LEN];
    for (;;) {
        if (read_op_header(s, header) != 0) {
            return 0;
        }
        switch (usbip_op_code(header)) {
        case OP_REQ_DEVLIST:
            handle_devlist(s);
            break;
        case OP_REQ_INFO:
            handle_info(s);
            break;
        case OP_REQ_IMPORT: {
            int rc = wait_for_import(s);
            if (rc <= 0) {
                /* Refused: the client may try again on a new connection, but
                 * this one is done. */
                return 0;
            }
            rc = handle_data_phase(s);
            end_data_phase(s);
            return rc;
        }
        default:
            LOG_WARN("unexpected operation %#06x", usbip_op_code(header));
            return -1;
        }
    }
}
