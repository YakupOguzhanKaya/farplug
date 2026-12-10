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

int usbip_client_transfer_ex(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                             size_t cap, size_t *actual, int32_t *status,
                             usbip_iso_desc_t *descs, size_t max_descs, size_t *n_descs) {
    uint8_t header[USBIP_CMD_HEADER_LEN];

    /* The caller builds most of the URB; the ids belong to this connection. */
    usbip_submit_t s = *urb;
    s.devid = c->devid;
    s.seqnum = ++c->seq;
    bool in = s.direction == USBIP_DIR_IN;

    if (!in && s.length > cap) {
        *status = -22; /* EINVAL: the caller's buffer is too small */
        *actual = 0;
        return 0;
    }

    usbip_encode_submit(header, &s);
    if (c->io.write_full(c->io.ctx, header, sizeof(header)) != 0) {
        return -1;
    }
    if (!in && s.length > 0 && c->io.write_full(c->io.ctx, data, s.length) != 0) {
        return -1;
    }

    for (;;) {
        if (c->io.read_full(c->io.ctx, header, sizeof(header)) != 0) {
            return -1;
        }
        uint32_t command = usbip_get_u32(header);
        if (command == RET_UNLINK) {
            /* A late cancel for some earlier URB; not this transfer's reply. */
            continue;
        }
        if (command != RET_SUBMIT) {
            return -1;
        }

        usbip_ret_t r;
        usbip_decode_ret_submit(header, &r);
        if (r.seqnum != s.seqnum) {
            continue;
        }

        *status = r.status;
        size_t moved = r.actual;
        if (moved > s.length) {
            moved = s.length;
        }
        if (in && moved > 0) {
            if (moved > cap) {
                /* Cannot happen with a well-behaved server, but a corrupt
                 * length must not overrun the caller's buffer. */
                return -1;
            }
            if (c->io.read_full(c->io.ctx, data, moved) != 0) {
                return -1;
            }
        }

        /* An isochronous URB is followed by one descriptor per packet. A device
         * with more packets than the caller can hold still has to be drained,
         * or the next reply would be read out of alignment. */
        size_t packets = 0;
        if (r.number_of_packets != 0 && r.number_of_packets != USBIP_NOP_NON_ISO) {
            packets = r.number_of_packets;
        }
        if (n_descs != NULL) {
            *n_descs = 0;
        }
        for (size_t i = 0; i < packets; i++) {
            uint8_t raw[USBIP_ISO_DESC_LEN];
            if (c->io.read_full(c->io.ctx, raw, sizeof(raw)) != 0) {
                return -1;
            }
            if (descs != NULL && i < max_descs) {
                usbip_decode_iso_desc(raw, &descs[i]);
            }
        }
        if (n_descs != NULL) {
            *n_descs = packets < max_descs ? packets : max_descs;
        }

        *actual = moved;
        return 0;
    }
}

int usbip_client_transfer(usbip_client_t *c, const usbip_submit_t *urb, uint8_t *data,
                          size_t cap, size_t *actual, int32_t *status) {
    return usbip_client_transfer_ex(c, urb, data, cap, actual, status, NULL, 0, NULL);
}

int usbip_client_unlink(usbip_client_t *c, uint32_t victim) {
    uint8_t header[USBIP_CMD_HEADER_LEN];
    memset(header, 0, sizeof(header));
    usbip_put_u32(header, CMD_UNLINK);
    usbip_put_u32(header + 4, ++c->seq);
    usbip_put_u32(header + 8, c->devid);
    usbip_put_u32(header + 20, victim);
    if (c->io.write_full(c->io.ctx, header, sizeof(header)) != 0) {
        return -1;
    }

    /* The server may still deliver the victim's own reply before the unlink's:
     * read until the RET_UNLINK arrives. */
    for (;;) {
        if (c->io.read_full(c->io.ctx, header, sizeof(header)) != 0) {
            return -1;
        }
        uint32_t command = usbip_get_u32(header);
        if (command == RET_UNLINK) {
            return 0;
        }
        if (command != RET_SUBMIT) {
            return -1;
        }
        /* Drop the payload of whichever transfer completed first. */
        usbip_ret_t r;
        usbip_decode_ret_submit(header, &r);
        uint8_t sink[64];
        size_t left = r.actual;
        while (left > 0) {
            size_t n = left < sizeof(sink) ? left : sizeof(sink);
            if (c->io.read_full(c->io.ctx, sink, n) != 0) {
                return -1;
            }
            left -= n;
        }
    }
}
