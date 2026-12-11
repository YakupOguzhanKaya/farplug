/* The transport a USB/IP session runs over.
 *
 * Both roles (server in session.c, client in client.c) need the same
 * operations, and both are tested on Linux over a socket, so this lives apart
 * from the wire format.
 */
#pragma once

#include <stddef.h>

typedef struct {
    /* Reads exactly len bytes. Returns 0 on success, -1 when the peer closed or
     * the connection failed. */
    int (*read_full)(void *ctx, void *buf, size_t len);
    /* Writes exactly len bytes. Returns 0 on success, -1 on failure. */
    int (*write_full)(void *ctx, const void *buf, size_t len);
    /* Serialise writers: replies are written from more than one task, and one
     * message must never be split by another. Optional when a single task does
     * all the writing. */
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    /* Makes a read blocked in another task return -1, e.g. by shutting the
     * socket down. Optional. */
    void (*shutdown)(void *ctx);
    void *ctx;
} usbip_io_t;

static inline void usbip_io_lock(const usbip_io_t *io) {
    if (io->lock != NULL) {
        io->lock(io->ctx);
    }
}

static inline void usbip_io_unlock(const usbip_io_t *io) {
    if (io->unlock != NULL) {
        io->unlock(io->ctx);
    }
}
