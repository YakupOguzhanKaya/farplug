/* Reboot straight into the ROM's download mode, which is what holding BOOT
 * while tapping RESET does by hand. esptool then finds the board without any
 * button presses; the flag lives in the RTC domain, so the reset it causes
 * re-enters the bootloader rather than the app.
 *
 * The USB side has to be handed over explicitly: this firmware runs its own
 * TinyUSB device, and without the persist flags the ROM comes up with a USB
 * peripheral it cannot enumerate — the board is then invisible until it is
 * unplugged.
 */
#pragma once

#include "esp_system.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/soc.h"
#include "rom/usb/chip_usb_dw_wrapper.h"
#include "rom/usb/usb_persist.h"

static inline void dongle_enter_download(void) {
    chip_usb_dw_prepare_persist();
    chip_usb_set_persist_flags(USBDC_PERSIST_ENA);
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
}
