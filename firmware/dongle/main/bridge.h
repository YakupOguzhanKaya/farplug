/* Attaches to a farplug server and mirrors the device's descriptors.
 *
 * This is the half of the dongle that can be built and reasoned about without
 * a gadget: find the device, import it, read its descriptors, and hand them to
 * the gadget layer. The gadget itself (TinyUSB) comes next.
 */
#pragma once

#include "config.h"

void bridge_start(dongle_config_t *cfg);

/* Installs the gadget now instead of on the bridge's own schedule. */
void bridge_attach(void);

/* Removes the gadget from the host and ends the session, then waits. The
 * server frees the device while this dongle is detached. */
void bridge_detach(void);
