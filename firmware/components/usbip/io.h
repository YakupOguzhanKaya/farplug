/* The transport a USB/IP session runs over.
 *
 * Both roles (server in session.c, client in client.c) need the same four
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
    void *ctx;
} usbip_io_t;
