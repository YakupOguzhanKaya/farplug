#include "session.h"

#include <errno.h>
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

/* Status the kernel expects when a device stalls. */
#define STATUS_STALL (-32)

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

/* The data phase: one reply per URB, in the order the URBs arrived. */
static int handle_data_phase(usbip_session_t *s) {
    uint8_t header[USBIP_CMD_HEADER_LEN];
    uint8_t reply[USBIP_CMD_HEADER_LEN];

    for (;;) {
        if (s->io.read_full(s->io.ctx, header, sizeof(header)) != 0) {
            LOG_INFO("client disconnected");
            return 0;
        }

        usbip_cmd_header_t h;
        usbip_decode_cmd_header(header, &h);

        if (h.command == CMD_SUBMIT) {
            usbip_submit_t urb;
            usbip_decode_submit(header, &urb);
            bool in = urb.direction == USBIP_DIR_IN;
            size_t len = urb.length;

            if (urb.number_of_packets != 0 &&
                urb.number_of_packets != USBIP_NOP_NON_ISO) {
                /* The ESP32 server cannot run isochronous transfers yet: its
                 * usb_host path is written for bulk and interrupt only. Issue
                 * #43. Saying so is better than answering as if it worked. */
                LOG_WARN("isochronous URB refused");
                usbip_encode_ret_submit(reply, sizeof(reply), urb.seqnum, -95 /* ENOTSUP */,
                                        false, NULL, 0);
                s->io.write_full(s->io.ctx, reply, sizeof(reply));
                if (!in) {
                    uint8_t sink[256];
                    size_t left = len;
                    while (left > 0) {
                        size_t n = left < sizeof(sink) ? left : sizeof(sink);
                        if (s->io.read_full(s->io.ctx, sink, n) != 0) {
                            return 0;
                        }
                        left -= n;
                    }
                }
                continue;
            }

            if (len > s->max_transfer) {
                LOG_WARN("URB of %zu bytes exceeds the %zu-byte buffer", len,
                         s->max_transfer);
                /* Still has to be answered, or the client waits forever. */
                usbip_encode_ret_submit(reply, sizeof(reply), urb.seqnum, -EINVAL, false,
                                        NULL, 0);
                s->io.write_full(s->io.ctx, reply, sizeof(reply));
                if (!in) {
                    /* The payload for a rejected OUT transfer is still in the
                     * socket and has to be drained. */
                    uint8_t sink[256];
                    size_t left = len;
                    while (left > 0) {
                        size_t n = left < sizeof(sink) ? left : sizeof(sink);
                        if (s->io.read_full(s->io.ctx, sink, n) != 0) {
                            return 0;
                        }
                        left -= n;
                    }
                }
                continue;
            }

            if (!in && len > 0) {
                if (s->io.read_full(s->io.ctx, s->scratch, len) != 0) {
                    return 0;
                }
            }

            size_t actual = 0;
            int32_t status = 0;
            int rc = s->backend->transfer(s->backend_ctx, &urb, s->scratch, len, &actual,
                                          &status);
            if (rc != 0) {
                LOG_WARN("device went away mid-session");
                return 0;
            }
            if (actual > len) {
                actual = len;
            }

            /* Header and payload go out separately: the payload already lives
             * in scratch, and copying it behind a header would need a second
             * buffer of the same size. */
            usbip_encode_ret_submit(reply, sizeof(reply), urb.seqnum, status, false, NULL,
                                    actual);
            if (s->io.write_full(s->io.ctx, reply, sizeof(reply)) != 0) {
                return 0;
            }
            if (in && actual > 0 &&
                s->io.write_full(s->io.ctx, s->scratch, actual) != 0) {
                return 0;
            }
        } else if (h.command == CMD_UNLINK) {
            /* The victim's seqnum sits where a submit keeps transfer_flags. */
            uint32_t victim = usbip_get_u32(header + 20);
            usbip_encode_ret_unlink(reply, sizeof(reply), victim, 0);
            s->io.write_full(s->io.ctx, reply, sizeof(reply));
        } else {
            LOG_WARN("unexpected data-phase command %" PRIu32, h.command);
            return -1;
        }
    }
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
    } else {
        status = USBIP_STATUS_OK;
        LOG_INFO("import of \"%s\": %04x:%04x", busid, device.device.vendor_id,
                 device.device.product_id);
    }

    uint8_t reply[USBIP_OP_HEADER_LEN + USBIP_DEVICE_LEN];
    size_t len = usbip_encode_import(reply, sizeof(reply), &device, status);
    if (s->io.write_full(s->io.ctx, reply, len) != 0) {
        return -1;
    }
    return status == USBIP_STATUS_OK ? 1 : 0;
}

int usbip_serve(usbip_session_t *s) {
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
            if (rc < 0) {
                return 0;
            }
            if (rc == 0) {
                /* Refused: the client may try another device on a new
                 * connection, but this one is done. */
                return 0;
            }
            return handle_data_phase(s);
        }
        default:
            LOG_WARN("unexpected operation %#06x", usbip_op_code(header));
            return -1;
        }
    }
}
