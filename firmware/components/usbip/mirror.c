#include "mirror.h"

#include <string.h>

int usbip_mirror_submit(usbip_mirror_t *m, const usbip_submit_t *urb,
                        const uint8_t *out_data, size_t out_len) {
    bool in = urb->direction == USBIP_DIR_IN;
    uint32_t host_seq = urb->seqnum;

    if (!in && (out_data == NULL || out_len < urb->length)) {
        /* The gadget must hand over exactly what its host sent; a short one is
         * a bug on its side, not something to paper over. */
        m->hooks.complete(m->hooks.ctx, host_seq, -22 /* EINVAL */, NULL, 0, NULL, 0);
        return 0;
    }

    /* OUT reads straight from the host's buffer, IN fills ours; the client
     * assigns its own seqnum, so the host's is carried separately. */
    uint8_t *data = in ? m->buf : (uint8_t *)out_data;
    size_t cap = in ? m->cap : out_len;

    usbip_iso_desc_t descs[8];
    size_t n_descs = 0;
    size_t actual = 0;
    int32_t status = 0;
    if (usbip_client_transfer_ex(&m->client, urb, data, cap, &actual, &status, descs,
                                 sizeof(descs) / sizeof(descs[0]), &n_descs) != 0) {
        return -1;
    }

    if (m->hooks.complete(m->hooks.ctx, host_seq, status, in ? m->buf : NULL, actual,
                          n_descs > 0 ? descs : NULL, n_descs) != 0) {
        return -1;
    }
    return 0;
}

int usbip_mirror_unlink(usbip_mirror_t *m, uint32_t seq) {
    return usbip_client_unlink(&m->client, seq);
}
