#include "usbip_proto.h"

#include <string.h>

void usbip_put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

void usbip_put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

uint16_t usbip_get_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t usbip_get_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

void usbip_put_op_header(uint8_t *out, uint16_t code, uint32_t status) {
    usbip_put_u16(out, USBIP_VERSION);
    usbip_put_u16(out + 2, code);
    usbip_put_u32(out + 4, status);
}

uint16_t usbip_op_code(const uint8_t header[USBIP_OP_HEADER_LEN]) {
    return usbip_get_u16(header + 2);
}

uint32_t usbip_op_status(const uint8_t header[USBIP_OP_HEADER_LEN]) {
    return usbip_get_u32(header + 4);
}

bool usbip_op_version_ok(const uint8_t header[USBIP_OP_HEADER_LEN]) {
    return usbip_get_u16(header) == USBIP_VERSION;
}

/* Copies at most size-1 bytes and zero-fills the rest, so the field is both
 * terminated and fully deterministic on the wire. */
static void put_field(uint8_t *out, const char *s, size_t size) {
    size_t n = strlen(s);
    if (n > size - 1) {
        n = size - 1;
    }
    memcpy(out, s, n);
    memset(out + n, 0, size - n);
}

static void get_field(char *out, const uint8_t *in, size_t size) {
    size_t n = 0;
    while (n < size && in[n] != 0) {
        n++;
    }
    memcpy(out, in, n);
    if (n < size) {
        out[n] = 0;
    } else {
        out[size - 1] = 0;
    }
}

void usbip_encode_device(uint8_t *out, const usbip_export_t *e) {
    const usbip_device_t *d = &e->device;
    put_field(out, e->path, USBIP_PATH_LEN);
    put_field(out + USBIP_PATH_LEN, e->busid, USBIP_BUSID_LEN);
    uint8_t *p = out + USBIP_PATH_LEN + USBIP_BUSID_LEN;
    usbip_put_u32(p, d->busnum);
    usbip_put_u32(p + 4, d->devnum);
    usbip_put_u32(p + 8, d->speed);
    usbip_put_u16(p + 12, d->vendor_id);
    usbip_put_u16(p + 14, d->product_id);
    usbip_put_u16(p + 16, d->bcd_device);
    p[18] = d->class;
    p[19] = d->subclass;
    p[20] = d->protocol;
    p[21] = d->configuration_value;
    p[22] = d->num_configurations;
    p[23] = d->num_interfaces;
}

bool usbip_decode_device(const uint8_t *in, usbip_device_t *device, char *path,
                         char *busid) {
    get_field(path, in, USBIP_PATH_LEN);
    get_field(busid, in + USBIP_PATH_LEN, USBIP_BUSID_LEN);
    const uint8_t *p = in + USBIP_PATH_LEN + USBIP_BUSID_LEN;
    device->busnum = usbip_get_u32(p);
    device->devnum = usbip_get_u32(p + 4);
    device->speed = usbip_get_u32(p + 8);
    device->vendor_id = usbip_get_u16(p + 12);
    device->product_id = usbip_get_u16(p + 14);
    device->bcd_device = usbip_get_u16(p + 16);
    device->class = p[18];
    device->subclass = p[19];
    device->protocol = p[20];
    device->configuration_value = p[21];
    device->num_configurations = p[22];
    device->num_interfaces = p[23];
    return true;
}

size_t usbip_encode_devlist(uint8_t *out, size_t cap, const usbip_export_t *devices,
                            size_t count) {
    size_t need = USBIP_OP_HEADER_LEN + 4;
    for (size_t i = 0; i < count; i++) {
        need += USBIP_DEVICE_LEN + 4u * devices[i].device.num_interfaces;
    }
    if (need > cap) {
        return 0;
    }

    usbip_put_op_header(out, OP_REP_DEVLIST, USBIP_STATUS_OK);
    usbip_put_u32(out + USBIP_OP_HEADER_LEN, (uint32_t)count);
    size_t off = USBIP_OP_HEADER_LEN + 4;
    for (size_t i = 0; i < count; i++) {
        usbip_encode_device(out + off, &devices[i]);
        off += USBIP_DEVICE_LEN;
        /* The client trusts bNumInterfaces for how many records to read, so
         * always emit exactly that many. */
        for (uint8_t n = 0; n < devices[i].device.num_interfaces; n++) {
            const usbip_interface_t *ifc = &devices[i].interfaces[n];
            out[off] = ifc->class;
            out[off + 1] = ifc->subclass;
            out[off + 2] = ifc->protocol;
            out[off + 3] = 0;
            off += 4;
        }
    }
    return off;
}

size_t usbip_encode_import(uint8_t *out, size_t cap, const usbip_export_t *device,
                           uint32_t status) {
    size_t need = USBIP_OP_HEADER_LEN;
    if (status == USBIP_STATUS_OK) {
        need += USBIP_DEVICE_LEN;
    }
    if (need > cap) {
        return 0;
    }
    usbip_put_op_header(out, OP_REP_IMPORT, status);
    if (status == USBIP_STATUS_OK) {
        usbip_encode_device(out + USBIP_OP_HEADER_LEN, device);
    }
    return need;
}

size_t usbip_encode_info(uint8_t *out, size_t cap, const char *json, size_t json_len) {
    size_t need = USBIP_OP_HEADER_LEN + 4 + json_len;
    if (need > cap) {
        return 0;
    }
    usbip_put_op_header(out, OP_REP_INFO, USBIP_STATUS_OK);
    usbip_put_u32(out + USBIP_OP_HEADER_LEN, (uint32_t)json_len);
    memcpy(out + USBIP_OP_HEADER_LEN + 4, json, json_len);
    return need;
}

void usbip_decode_cmd_header(const uint8_t in[USBIP_CMD_HEADER_LEN],
                             usbip_cmd_header_t *h) {
    h->command = usbip_get_u32(in);
    h->seqnum = usbip_get_u32(in + 4);
    h->devid = usbip_get_u32(in + 8);
    h->direction = usbip_get_u32(in + 12);
    h->ep = usbip_get_u32(in + 16);
}

void usbip_decode_submit(const uint8_t in[USBIP_CMD_HEADER_LEN], usbip_submit_t *s) {
    usbip_cmd_header_t h;
    usbip_decode_cmd_header(in, &h);
    s->seqnum = h.seqnum;
    s->devid = h.devid;
    s->direction = h.direction;
    s->ep = h.ep;
    s->flags = usbip_get_u32(in + 20);
    s->length = usbip_get_u32(in + 24);
    s->start_frame = usbip_get_u32(in + 28);
    s->number_of_packets = usbip_get_u32(in + 32);
    s->interval = usbip_get_u32(in + 36);
    memcpy(s->setup, in + 40, 8);
}

/* The 20-byte basic header every data-phase message starts with. */
static void put_cmd_header(uint8_t *out, uint32_t command, uint32_t seqnum,
                           uint32_t direction, uint32_t ep) {
    usbip_put_u32(out, command);
    usbip_put_u32(out + 4, seqnum);
    usbip_put_u32(out + 8, 0); /* devid: the client uses it for its own bookkeeping */
    usbip_put_u32(out + 12, direction);
    usbip_put_u32(out + 16, ep);
}

size_t usbip_encode_ret_submit(uint8_t *out, size_t cap, uint32_t seqnum,
                               int32_t status, bool in, const uint8_t *data,
                               size_t len) {
    size_t need = USBIP_CMD_HEADER_LEN + (in ? len : 0);
    if (need > cap) {
        return 0;
    }
    memset(out, 0, USBIP_CMD_HEADER_LEN);
    put_cmd_header(out, RET_SUBMIT, seqnum, in ? USBIP_DIR_IN : USBIP_DIR_OUT, 0);
    usbip_put_u32(out + 20, (uint32_t)status);
    usbip_put_u32(out + 24, (uint32_t)len);
    /* start_frame, number_of_packets and error_count stay zero: farplug never
     * asks for isochronous transfers. */
    if (in && len > 0) {
        memcpy(out + USBIP_CMD_HEADER_LEN, data, len);
    }
    return need;
}

size_t usbip_encode_ret_unlink(uint8_t *out, size_t cap, uint32_t seqnum,
                               int32_t status) {
    if (cap < USBIP_CMD_HEADER_LEN) {
        return 0;
    }
    memset(out, 0, USBIP_CMD_HEADER_LEN);
    put_cmd_header(out, RET_UNLINK, seqnum, USBIP_DIR_OUT, 0);
    usbip_put_u32(out + 20, (uint32_t)status);
    return USBIP_CMD_HEADER_LEN;
}

size_t usbip_encode_submit(uint8_t out[USBIP_CMD_HEADER_LEN], const usbip_submit_t *s) {
    memset(out, 0, USBIP_CMD_HEADER_LEN);
    usbip_put_u32(out, CMD_SUBMIT);
    usbip_put_u32(out + 4, s->seqnum);
    usbip_put_u32(out + 8, s->devid);
    usbip_put_u32(out + 12, s->direction);
    usbip_put_u32(out + 16, s->ep);
    usbip_put_u32(out + 20, s->flags);
    usbip_put_u32(out + 24, s->length);
    usbip_put_u32(out + 28, s->start_frame);
    usbip_put_u32(out + 32, s->number_of_packets);
    usbip_put_u32(out + 36, s->interval);
    memcpy(out + 40, s->setup, 8);
    return USBIP_CMD_HEADER_LEN;
}

void usbip_encode_iso_desc(uint8_t out[USBIP_ISO_DESC_LEN], const usbip_iso_desc_t *d) {
    usbip_put_u32(out, d->offset);
    usbip_put_u32(out + 4, d->length);
    usbip_put_u32(out + 8, d->actual_length);
    usbip_put_u32(out + 12, (uint32_t)d->status);
}

void usbip_decode_iso_desc(const uint8_t in[USBIP_ISO_DESC_LEN], usbip_iso_desc_t *d) {
    d->offset = usbip_get_u32(in);
    d->length = usbip_get_u32(in + 4);
    d->actual_length = usbip_get_u32(in + 8);
    d->status = (int32_t)usbip_get_u32(in + 12);
}

void usbip_decode_ret_submit(const uint8_t in[USBIP_CMD_HEADER_LEN], usbip_ret_t *r) {
    r->seqnum = usbip_get_u32(in + 4);
    r->status = (int32_t)usbip_get_u32(in + 20);
    r->actual = usbip_get_u32(in + 24);
    r->number_of_packets = usbip_get_u32(in + 32);
}
