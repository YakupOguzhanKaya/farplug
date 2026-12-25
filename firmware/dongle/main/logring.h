/* A log ring that the HTTP API can serve.
 *
 * Debugging a USB device whose only port is the console is a dead end: once
 * TinyUSB takes the port, the reason it failed is exactly what you can no
 * longer read. So the firmware keeps the last few kilobytes of log and hands
 * them out over /log on the network.
 */
#pragma once

#include <stddef.h>

void logring_start(void);

/* Copies the buffered log into `buf`, oldest first, and clears it. Returns the
 * number of bytes written. */
size_t logring_take(char *buf, size_t cap);
