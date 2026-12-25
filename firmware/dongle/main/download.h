/* Reboot straight into the ROM's download mode, which is what holding BOOT
 * while tapping RESET does by hand: esptool then finds the board without any
 * button presses.
 *
 * The USB port has to be handed over first. TinyUSB owns the USB device
 * controller and the PHY shared with the ROM's USB-Serial-JTAG; restarting
 * with that still installed leaves the ROM enumerating but never answering a
 * control request, and the board is then invisible until it is unplugged.
 * Uninstalling deletes the PHY, so the ROM brings up its own.
 *
 * The real work runs in its own task: the caller is an HTTP or console
 * handler, and tearing the USB stack down from under it would be rude.
 */
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/soc.h"
#include "tinyusb.h"

#include "console.h"
#include "gadget.h"

static void dongle_download_task(void *arg) {
    /* Let the reply reach the person who pressed the button. */
    vTaskDelay(pdMS_TO_TICKS(400));

    /* Tear the USB stack down through the owners that know how: the gadget
     * worker must be stopped under its lock before TinyUSB is deinited (doing
     * it raw while the worker is inside TinyUSB crashes and reboots into the
     * app instead of the ROM). Setup mode owns the port through TinyUSB alone,
     * so a plain uninstall is the fallback. */
    gadget_uninstall();
    console_stop();
    esp_err_t err = tinyusb_driver_uninstall();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW("download", "could not release USB: %s", esp_err_to_name(err));
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
    vTaskDelete(NULL);
}

static inline void dongle_enter_download(void) {
    xTaskCreate(dongle_download_task, "download", 4096, NULL, 5, NULL);
}
