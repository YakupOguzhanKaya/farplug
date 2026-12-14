/* What the dongle needs to know to be useful: the Wi-Fi it joins, and the
 * farplug server and device it mirrors. Kept in NVS so it survives a reboot;
 * menuconfig provides the first-boot defaults.
 *
 * Wi-Fi in NVS is what makes a board usable without reflashing: an empty SSID
 * means nothing has been set up yet, and the dongle then comes up as a USB
 * network adapter with the setup page instead of joining anything.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DONGLE_SERVER_LEN 64
#define DONGLE_BUSID_LEN 32
#define DONGLE_SSID_LEN 33  /* 32 bytes plus the terminator */
#define DONGLE_PASS_LEN 65  /* 64 bytes plus the terminator */

typedef struct {
    char server[DONGLE_SERVER_LEN];
    char busid[DONGLE_BUSID_LEN];
    char ssid[DONGLE_SSID_LEN];
    char pass[DONGLE_PASS_LEN];
    uint8_t led; /* status LED brightness, percent */
} dongle_config_t;

void config_load(dongle_config_t *cfg);
bool config_save(const dongle_config_t *cfg);

/* Wi-Fi is saved on its own and needs a reconnect; the server and device
 * change while running, so both bump the same generation counter. */
bool config_save_wifi(dongle_config_t *cfg, const char *ssid, const char *pass);
bool config_forget_wifi(dongle_config_t *cfg);

/* Nothing set up: the board has no Wi-Fi to join. */
static inline bool config_has_wifi(const dongle_config_t *cfg) {
    return cfg->ssid[0] != 0;
}

/* Bumped on every save, so the bridge can notice a change without polling. */
unsigned config_generation(void);
