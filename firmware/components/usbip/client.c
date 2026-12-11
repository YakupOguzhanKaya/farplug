#include "client.h"

#include <string.h>

static int write_header(const usbip_io_t *io, uint16_t code, uint32_t status) {
    uint8_t h[USBIP_OP_HEADER_LEN];
    usbip_put_op_header(h, code, status);
    return io->write_full(io->ctx, h, sizeof(h));
}

/* The 312-byte device record, which both replies start with. */
static int read_device_record(const usbip_io_t *io, usbip_remote_t *out) {
    uint8_t rec[USBIP_DEVICE_LEN];
    if (io->read_full(io->ctx, rec, sizeof(rec)) != 0) {
        return -1;
    }
    usbip_decode_device(rec, &out->device, out->path, out->busid);
    return 0;
}

/* Only the device list carries the interface records; the import reply stops
 * after the device record. */
static int read_interfaces(const usbip_io_t *io, usbip_remote_t *out) {
    uint8_t n = out->device.num_interfaces;
    if (n > USBIP_CLIENT_MAX_INTERFACES) {
        /* Drain the excess records so the stream stays aligned, then clamp. */
        uint8_t skip[4];
        for (uint8_t i = USBIP_CLIENT_MAX_INTERFACES; i < n; i++) {
            if (io->read_full(io->ctx, skip, sizeof(skip)) != 0) {
                return -1;
            }
        }
        n = USBIP_CLIENT_MAX_INTERFACES;
    }
    for (uint8_t i = 0; i < n; i++) {
        uint8_t rec4[4];
        if (io->read_full(io->ctx, rec4, sizeof(rec4)) != 0) {
            return -1;
        }
        out->interfaces[i].class = rec4[0];
        out->interfaces[i].subclass = rec4[1];
        out->interfaces[i].protocol = rec4[2];
    }
    return 0;
}

int usbip_client_list(const usbip_io_t *io, usbip_remote_t *out, int cap) {
    if (write_header(io, OP_REQ_DEVLIST, 0) != 0) {
        return -1;
    }

    uint8_t header[USBIP_OP_HEADER_LEN + 4];
    if (io->read_full(io->ctx, header, sizeof(header)) != 0) {
        return -1;
    }
    if (!usbip_op_version_ok(header) || usbip_op_code(header) != OP_REP_DEVLIST) {
        return -1;
    }
    if (usbip_op_status(header) != USBIP_STATUS_OK) {
        return -1;
    }

    uint32_t count = usbip_get_u32(header + USBIP_OP_HEADER_LEN);
    int kept = 0;
    for (uint32_t i = 0; i < count; i++) {
        usbip_remote_t scratch;
        usbip_remote_t *slot = kept < cap ? &out[kept] : &scratch;
        if (read_device_record(io, slot) != 0 || read_interfaces(io, slot) != 0) {
            return -1;
        }
        if (kept < cap) {
            kept++;
        }
    }
    return kept;
}

int usbip_client_import(usbip_client_t *c, const char *busid, usbip_remote_t *out,
                        uint32_t *status) {
    uint8_t req[USBIP_OP_HEADER_LEN + USBIP_BUSID_LEN];
    memset(req, 0, sizeof(req));
    usbip_put_op_header(req, OP_REQ_IMPORT, 0);
    size_t n = strlen(busid);
    if (n >= USBIP_BUSID_LEN) {
        n = USBIP_BUSID_LEN - 1;
    }
    memcpy(req + USBIP_OP_HEADER_LEN, busid, n);

    if (c->io.write_full(c->io.ctx, req, sizeof(req)) != 0) {
        return -1;
    }

    uint8_t header[USBIP_OP_HEADER_LEN];
    if (c->io.read_full(c->io.ctx, header, sizeof(header)) != 0) {
        return -1;
    }
    if (!usbip_op_version_ok(header) || usbip_op_code(header) != OP_REP_IMPORT) {
        return -1;
    }
    uint32_t s = usbip_op_status(header);
    if (status != NULL) {
        *status = s;
    }
    if (s != USBIP_STATUS_OK) {
        return 1;
    }
    if (read_device_record(&c->io, out) != 0) {
        return -1;
    }
    c->devid = (out->device.busnum << 16) | (out->device.devnum & 0xffffu);
    return 0;
}

static usbip_client_pending_t *find_pending(usbip_client_t *c, uint32_t seqnum) {
    for (size_t i = 0; i < USBIP_CLIENT_MAX_PENDING; i++) {
        if (c->pending[i].used && c->pending[i].seqnum == seqnum) {
            return &c->pending[i];
        }
    }
    return NULL;
}

int usbip_client_submit(usbip_client_t *c, const usbip_submit_t *urb, const uint8_t *data,
                        uint32_t tag, uint32_t *seqnum) {
    uint8_t header[USBIP_CMD_HEADER_LEN];
    bool in = urb->direction == USBIP_DIR_IN;

    usbip_io_lock(&c->io);
    usbip_client_pending_t *p = NULL;
    for (size_t i = 0; i < USBIP_CLIENT_MAX_PENDING && p == NULL; i++) {
        if (!c->pending[i].used) {
            p = &c->pending[i];
        }
    }
    if (p == NULL) {
        usbip_io_unlock(&c->io);
        return -1;
    }

    /* The caller builds most of the URB; the ids belong to this connection. */
    usbip_submit_t s = *urb;
    s.devid = c->devid;
    s.seqnum = ++c->seq;
    if (in) {
        s.flags |= USBIP_URB_DIR_IN;
    }
    *p = (usbip_client_pending_t){.seqnum = s.seqnum, .tag = tag, .in = in, .used = true};

    usbip_encode_submit(header, &s);
    int rc = c->io.write_full(c->io.ctx, header, sizeof(header));
    if (rc == 0 && !in && s.length > 0) {
        rc = c->io.write_full(c->io.ctx, data, s.length);
    }
    if (rc != 0) {
        p->used = false;
    }
    usbip_io_unlock(&c->io);
    if (rc == 0 && seqnum != NULL) {
        *seqnum = s.seqnum;
    }
    return rc == 0 ? 0 : -1;
}

int usbip_client_send_unlink(usbip_client_t *c, uint32_t victim, uint32_t tag,
                             uint32_t *seqnum) {
    uint8_t header[USBIP_CMD_HEADER_LEN];
    memset(header, 0, sizeof(header));
    usbip_io_lock(&c->io);
    uint32_t s = ++c->seq;
    /* Recorded before it goes out: the reader may see the reply at once. */
    for (size_t i = 0; i < sizeof(c->unlinks) / sizeof(c->unlinks[0]); i++) {
        if (!c->unlinks[i].used) {
            c->unlinks[i] = (usbip_client_pending_t){.seqnum = s, .tag = tag, .used = true};
            break;
        }
    }
    usbip_put_u32(header, CMD_UNLINK);
    usbip_put_u32(header + 4, s);
    usbip_put_u32(header + 8, c->devid);
    usbip_put_u32(header + 20, victim);
    int rc = c->io.write_full(c->io.ctx, header, sizeof(header));
    usbip_io_unlock(&c->io);
    if (rc == 0 && seqnum != NULL) {
        *seqnum = s;
    }
    return rc == 0 ? 0 : -1;
}

int usbip_client_read_header(usbip_client_t *c, usbip_client_reply_t *r) {
    uint8_t header[USBIP_CMD_HEADER_LEN];
    if (c->io.read_full(c->io.ctx, header, sizeof(header)) != 0) {
        return -1;
    }
    memset(r, 0, sizeof(*r));
    r->command = usbip_get_u32(header);
    r->seqnum = usbip_get_u32(header + 4);
    r->status = (int32_t)usbip_get_u32(header + 20);
    if (r->command == RET_UNLINK) {
        usbip_io_lock(&c->io);
        for (size_t i = 0; i < sizeof(c->unlinks) / sizeof(c->unlinks[0]); i++) {
            if (c->unlinks[i].used && c->unlinks[i].seqnum == r->seqnum) {
                r->tag = c->unlinks[i].tag;
                c->unlinks[i].used = false;
            }
        }
        usbip_io_unlock(&c->io);
        return 0;
    }
    if (r->command != RET_SUBMIT) {
        return -1;
    }

    usbip_ret_t ret;
    usbip_decode_ret_submit(header, &ret);
    if (ret.actual > USBIP_MAX_TRANSFER) {
        return -1; /* a corrupt length; the stream cannot be trusted */
    }
    r->actual = ret.actual;
    if (ret.number_of_packets != 0 && ret.number_of_packets != USBIP_NOP_NON_ISO) {
        r->packets = ret.number_of_packets;
    }

    usbip_io_lock(&c->io);
    usbip_client_pending_t *p = find_pending(c, r->seqnum);
    if (p != NULL) {
        r->tag = p->tag;
        r->in = p->in;
        p->used = false;
    }
    usbip_io_unlock(&c->io);
    /* Whether a payload follows depends on the direction we remember; for a
     * seqnum we never sent there is no telling, and no way to stay aligned. */
    return p != NULL ? 0 : -1;
}

int usbip_client_read_payload(usbip_client_t *c, usbip_client_reply_t *r, uint8_t *data,
                              size_t cap, usbip_iso_desc_t *descs, size_t max_descs) {
    if (r->command != RET_SUBMIT) {
        return 0;
    }
    if (r->in && r->actual > 0) {
        size_t keep = data != NULL && r->actual > cap ? cap : r->actual;
        if (data == NULL) {
            keep = 0;
        }
        if (keep > 0 && c->io.read_full(c->io.ctx, data, keep) != 0) {
            return -1;
        }
        uint8_t sink[64];
        for (size_t left = r->actual - keep; left > 0;) {
            size_t n = left < sizeof(sink) ? left : sizeof(sink);
            if (c->io.read_full(c->io.ctx, sink, n) != 0) {
                return -1;
            }
            left -= n;
        }
        if (data != NULL) {
            r->actual = keep;
        }
    }
    /* An isochronous reply is followed by one descriptor per packet. More than
     * the caller can hold still have to be read, or the next reply would be
     * read out of alignment. */
    for (size_t i = 0; i < r->packets; i++) {
        uint8_t raw[USBIP_ISO_DESC_LEN];
        if (c->io.read_full(c->io.ctx, raw, sizeof(raw)) != 0) {
            return -1;
        }
        if (descs != NULL && i < max_descs) {
            usbip_decode_iso_desc(raw, &descs[i]);
        }
    }
    return 0;
}

int usbip_client_transfer_ex(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                             size_t cap, size_t *actual, int32_t *status,
                             usbip_iso_desc_t *descs, size_t max_descs, size_t *n_descs) {
    bool in = urb->direction == USBIP_DIR_IN;
    if (n_descs != NULL) {
        *n_descs = 0;
    }
    if (!in && urb->length > cap) {
        *status = -USBIP_EINVAL; /* the caller's buffer is too small */
        *actual = 0;
        return 0;
    }

    uint32_t seqnum;
    if (usbip_client_submit(c, urb, data, 0, &seqnum) != 0) {
        return -1;
    }
    for (;;) {
        usbip_client_reply_t r;
        if (usbip_client_read_header(c, &r) != 0) {
            return -1;
        }
        bool mine = r.command == RET_SUBMIT && r.seqnum == seqnum;
        if (usbip_client_read_payload(c, &r, mine && in ? data : NULL, cap,
                                      mine ? descs : NULL, max_descs) != 0) {
            return -1;
        }
        if (!mine) {
            continue; /* a late reply to something else, or an unlink */
        }
        *status = r.status;
        *actual = r.actual > urb->length ? urb->length : r.actual;
        if (n_descs != NULL) {
            *n_descs = r.packets < max_descs ? r.packets : max_descs;
        }
        return 0;
    }
}

int usbip_client_transfer(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                          size_t cap, size_t *actual, int32_t *status) {
    return usbip_client_transfer_ex(c, urb, data, cap, actual, status, NULL, 0, NULL);
}

int usbip_client_unlink(usbip_client_t *c, uint32_t victim) {
    uint32_t seqnum;
    if (usbip_client_send_unlink(c, victim, 0, &seqnum) != 0) {
        return -1;
    }
    /* The victim's own reply may still arrive before the unlink's. */
    for (;;) {
        usbip_client_reply_t r;
        if (usbip_client_read_header(c, &r) != 0 ||
            usbip_client_read_payload(c, &r, NULL, 0, NULL, 0) != 0) {
            return -1;
        }
        if (r.command == RET_UNLINK && r.seqnum == seqnum) {
            return 0;
        }
    }
}
