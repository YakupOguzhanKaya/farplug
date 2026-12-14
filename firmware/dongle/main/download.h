/* Reboot straight into the ROM's download mode, which is what holding BOOT
 * while tapping RESET does by hand: esptool then finds the board without any
 * button presses.
 *
 * Only the RTC flag, nothing about the USB peripheral. Telling the ROM the USB
 * was already initialized (USBDC_PERSIST_ENA) is for boards whose console is
 * the USB-Serial-JTAG; this firmware runs its own TinyUSB device, and with
 * that flag the ROM skips its own setup, enumerates halfway and then never
 * answers a control request.
 */
#pragma once

#include "esp_system.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/soc.h"

static inline void dongle_enter_download(void) {
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}
