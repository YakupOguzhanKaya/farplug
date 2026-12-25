#include "descriptors.h"

#include <string.h>

#define FULL_SPEED_MAX_PACKET 64

#define CLASS_MASS_STORAGE 0x08
#define PROTOCOL_BULK_ONLY 0x50
#define BOT_COMMAND_LEN 31

/* Walks the descriptors, calling back for each one. Stops at `len`. */
static size_t walk(const uint8_t *blob, size_t len, bool (*visit)(const uint8_t *, void *),
                   void *ctx) {
    size_t off = 0;
    size_t seen = 0;
    while (off + 2 <= len) {
        uint8_t blen = blob[off];
        if (blen < 2 || off + blen > len) {
            return 0;
        }
        if (visit != NULL) {
            if (!visit(blob + off, ctx)) {
                return 0;
            }
        }
        seen++;
        off += blen;
    }
    return seen == 0 ? 0 : off;
}

bool usb_parse_config(const uint8_t *blob, size_t len, usb_config_info_t *out) {
    /* wTotalLength may be shorter than the buffer handed over. */
    if (len >= 4) {
        size_t total = (size_t)blob[2] | ((size_t)blob[3] << 8);
        if (total >= 4 && total < len) {
            len = total;
        }
    }
    if (len < 9 || blob[1] != USB_DT_CONFIG) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->n_interfaces = blob[4];

    uint8_t interface = 0;
    bool bulk_only = false;
    size_t off = 0;
    while (off + 2 <= len) {
        uint8_t blen = blob[off];
        if (blen < 2 || off + blen > len) {
            return false;
        }
        if (blob[off + 1] == USB_DT_INTERFACE && blen >= 9) {
            interface = blob[off + 2];
            bulk_only = blob[off + 5] == CLASS_MASS_STORAGE && blob[off + 7] == PROTOCOL_BULK_ONLY;
        }
        if (blob[off + 1] == USB_DT_ENDPOINT && blen >= 7) {
            if (out->n_endpoints >= USB_DESC_MAX_ENDPOINTS) {
                return false;
            }
            usb_endpoint_info_t *ep = &out->endpoints[out->n_endpoints++];
            ep->interface = interface;
            ep->bulk_only = bulk_only;
            ep->address = blob[off + 2];
            ep->attributes = blob[off + 3];
            ep->max_packet = (uint16_t)(blob[off + 4] | (blob[off + 5] << 8));
            ep->interval = blob[off + 6];
        }
        off += blen;
    }
    return true;
}

struct rewrite_ctx {
    const uint8_t *addresses;
    size_t count;
    size_t used;
    bool ok;
};

static bool rewrite_visit(const uint8_t *desc, void *raw) {
    struct rewrite_ctx *c = raw;
    if (desc[1] != USB_DT_ENDPOINT) {
        return true;
    }
    if (c->used >= c->count) {
        /* More endpoints than the gadget can serve: refuse rather than invent
         * an address the endpoint hardware does not have. */
        c->ok = false;
        return false;
    }
    uint8_t direction = desc[2] & 0x80u;
    uint8_t number = (uint8_t)(c->addresses[c->used] & 0x0fu);
    c->used++;

    /* The blob is const in the signature of the visitor, but the caller owns a
     * mutable copy; casting away const here keeps the visitor signature small. */
    uint8_t *mutable_desc = (uint8_t *)desc;
    mutable_desc[2] = (uint8_t)(direction | number);

    uint16_t max = (uint16_t)(desc[4] | (desc[5] << 8));
    if (max > FULL_SPEED_MAX_PACKET) {
        max = FULL_SPEED_MAX_PACKET;
        mutable_desc[4] = (uint8_t)max;
        mutable_desc[5] = (uint8_t)(max >> 8);
    }
    return true;
}

bool usb_rewrite_endpoints(uint8_t *blob, size_t len, const uint8_t *addresses,
                           size_t count) {
    if (len >= 4) {
        size_t total = (size_t)blob[2] | ((size_t)blob[3] << 8);
        if (total >= 4 && total < len) {
            len = total;
        }
    }
    if (len < 9 || blob[1] != USB_DT_CONFIG) {
        return false;
    }

    struct rewrite_ctx ctx = {.addresses = addresses, .count = count, .used = 0, .ok = true};
    if (walk(blob, len, rewrite_visit, &ctx) == 0 || !ctx.ok) {
        return false;
    }
    /* Every address must have been used, or the mapping is wrong. */
    return ctx.used == count;
}

bool usb_bot_command(const uint8_t *packet, size_t len, uint32_t *in_left,
                     uint32_t *out_left) {
    if (len != BOT_COMMAND_LEN || memcmp(packet, "USBC", 4) != 0) {
        return false;
    }
    uint32_t length = (uint32_t)packet[8] | ((uint32_t)packet[9] << 8) |
                      ((uint32_t)packet[10] << 16) | ((uint32_t)packet[11] << 24);
    bool in = (packet[12] & 0x80u) != 0;
    *in_left = in ? length : 0;
    *out_left = in ? 0 : length;
    return true;
}

bool usb_bot_needs_zlp(uint32_t *in_left, size_t len, size_t max_packet) {
    *in_left = len < *in_left ? *in_left - (uint32_t)len : 0;
    return *in_left > 0 && len > 0 && max_packet != 0 && len % max_packet == 0;
}
