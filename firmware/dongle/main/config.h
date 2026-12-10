/* Where the dongle points: a farplug server and the busid it exports. Kept in
 * NVS so it survives a reboot; menuconfig provides the first-boot defaults. */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#define DONGLE_SERVER_LEN 64
#define DONGLE_BUSID_LEN 32

typedef struct {
    char server[DONGLE_SERVER_LEN];
    char busid[DONGLE_BUSID_LEN];
} dongle_config_t;

void config_load(dongle_config_t *cfg);
bool config_save(const dongle_config_t *cfg);

/* Bumped on every save, so the bridge can notice a change without polling. */
unsigned config_generation(void);
