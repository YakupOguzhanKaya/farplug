/* Shows what the dongle is doing on the board's addressable LED.
 *
 * These Super Mini boards carry a WS2812 on one pin (21 here, but it differs
 * between clones, which is why it is configurable). Three states matter and
 * one look should be enough to tell them apart:
 *
 *   breathing blue  waiting: no Wi-Fi, or dialing the server
 *   green           the device is presented to this host
 *   amber           parked: configured, not presented
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    DONGLE_LED_OFF = 0,  /* no light at all */
    DONGLE_LED_SETUP,    /* no network: setup mode */
    DONGLE_LED_CONNECTING,
    DONGLE_LED_ATTACHED,
    DONGLE_LED_DETACHED,
} dongle_led_t;

/* percent 0..100 of full brightness; 0 turns the LED off. */
void led_init(uint8_t percent);
void led_state(dongle_led_t state);
void led_brightness(uint8_t percent);

/* Sends one frame to an arbitrary pin, for finding which one a board's LED is
 * on. Returns false when the pin could not be driven. */
bool led_send(int gpio, uint8_t r, uint8_t g, uint8_t b);
