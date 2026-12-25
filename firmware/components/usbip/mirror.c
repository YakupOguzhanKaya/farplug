#include "mirror.h"

#include <string.h>

int usbip_mirror_submit(usbip_mirror_t *m, const usbip_submit_t *urb,
                        const uint8_t *out_data, size_t out_len, uint32_t tag) {
    bool in = urb->direction == USBIP_DIR_IN;
    if (!in && (out_data == NULL || out_len < urb->length)) {
        /* The gadget must hand over exactly what its host sent; a short one is
         * a bug on its side, not something to paper over. */
        m->hooks.complete(m->hooks.ctx, tag, -USBIP_EINVAL, NULL, 0, NULL, 0);
        return 0;
    }
    if (in && urb->length > m->cap) {
        m->hooks.complete(m->hooks.ctx, tag, -USBIP_EINVAL, NULL, 0, NULL, 0);
        return 0;
    }
    return usbip_client_submit(&m->client, urb, in ? NULL : out_data, tag, NULL);
}

int usbip_mirror_submit_reads(usbip_mirror_t *m, const usbip_submit_t *urb,
                              const uint32_t *tags, size_t count) {
    if (urb->direction != USBIP_DIR_IN || urb->length > m->cap) {
        return -1;
    }
    return usbip_client_submit_reads(&m->client, urb, tags, count);
}

int usbip_mirror_unlink(usbip_mirror_t *m, uint32_t tag) {
    usbip_client_t *c = &m->client;
    uint32_t victim = 0;
    bool found = false;
    usbip_io_lock(&c->io);
    for (size_t i = 0; i < USBIP_CLIENT_MAX_PENDING; i++) {
        if (c->pending[i].used && c->pending[i].tag == tag) {
            victim = c->pending[i].seqnum;
            found = true;
            break;
        }
    }
    usbip_io_unlock(&c->io);
    if (!found) {
        return 0;
    }

    return usbip_client_send_unlink(c, victim, tag, NULL);
}

int usbip_mirror_cancel(usbip_mirror_t *m, uint32_t tag, uint32_t mask) {
    return usbip_client_cancel(&m->client, tag, mask);
}

int usbip_mirror_pump(usbip_mirror_t *m) {
    usbip_client_reply_t r;
    usbip_iso_desc_t descs[8];
    if (usbip_client_read_header(&m->client, &r) != 0 ||
        usbip_client_read_payload(&m->client, &r, m->buf, m->cap, descs,
                                  sizeof(descs) / sizeof(descs[0])) != 0) {
        return -1;
    }

    if (r.command == RET_UNLINK) {
        if (m->hooks.unlinked != NULL) {
            m->hooks.unlinked(m->hooks.ctx, r.tag, r.status == -USBIP_ECONNRESET);
        }
        return 0;
    }

    size_t n_descs = r.packets < 8 ? r.packets : 8;
    m->hooks.complete(m->hooks.ctx, r.tag, r.status, r.in ? m->buf : NULL, r.actual,
                      n_descs > 0 ? descs : NULL, n_descs);
    return 0;
}
