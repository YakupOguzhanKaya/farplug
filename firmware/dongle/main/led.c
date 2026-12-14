#include "led.h"

#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define PIN CONFIG_DONGLE_LED_GPIO
#define RES_HZ 10000000 /* 0.1 us per tick: a WS2812 bit needs fine steps */
#define TICK_MS 50
#define BLINK_MS 1000

static volatile dongle_led_t s_state = DONGLE_LED_OFF;
static volatile dongle_led_t s_previous = DONGLE_LED_OFF;
static volatile int64_t s_changed_us;
static volatile uint8_t s_percent = CONFIG_DONGLE_LED_BRIGHTNESS;

/* A connection that takes a second or two is not worth announcing: the attach
 * would flash blue and turn green before anyone could read it. */
#define CONNECTING_GRACE_US 2500000

/* One WS2812 bit is 1.25 us of high-then-low. A 1 is long high, short low; a
 * 0 the other way round. Durations are in 0.1 us ticks. */
static rmt_symbol_word_t ws_bit(bool one) {
    rmt_symbol_word_t s = {
        .level0 = 1,
        .duration0 = one ? 7 : 3,
        .level1 = 0,
        .duration1 = one ? 5 : 9,
    };
    return s;
}

static void ws_send(rmt_channel_handle_t tx, rmt_encoder_handle_t enc, uint8_t r, uint8_t g,
                    uint8_t b) {
    /* This strip takes red first. The usual WS2812 order is green first, and
     * getting it wrong is not a subtle colour shift: red arrives as green. */
    const uint8_t bytes[3] = {r, g, b};
    rmt_symbol_word_t frame[3 * 8 + 1];
    size_t n = 0;
    for (int i = 0; i < 3; i++) {
        for (int bit = 7; bit >= 0; bit--) {
            frame[n++] = ws_bit((bytes[i] >> bit) & 1);
        }
    }
    /* A long low latches the frame: without it the strip shows nothing. The
     * reset has to be generous -- 50 us works on old WS2812B and is ignored by
     * newer chips, which is how a strip ends up stuck on one colour. */
    frame[n++] = (rmt_symbol_word_t){
        .level0 = 0,
        .duration0 = 3000, /* 300 us */
        .level1 = 0,
        .duration1 = 0,
    };

    /* Twice: a strip that missed the first reset still takes the second, and a
     * repeated frame is harmless. */
    rmt_transmit_config_t send = {.loop_count = 0};
    for (int pass = 0; pass < 2; pass++) {
        if (rmt_transmit(tx, enc, frame, n * sizeof(frame[0]), &send) != ESP_OK) {
            ESP_LOGW("led", "transmit refused");
            break;
        }
        if (rmt_tx_wait_all_done(tx, 20) != ESP_OK) {
            break;
        }
    }
}

static bool open(rmt_channel_handle_t *tx, rmt_encoder_handle_t *enc) {
    rmt_tx_channel_config_t cfg = {
        .gpio_num = PIN,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RES_HZ,
        .mem_block_symbols = 48,
        .trans_queue_depth = 1,
    };
    rmt_copy_encoder_config_t enc_cfg; /* the config type is empty */
    if (rmt_new_tx_channel(&cfg, tx) != ESP_OK) {
        return false;
    }
    if (rmt_new_copy_encoder(&enc_cfg, enc) != ESP_OK || rmt_enable(*tx) != ESP_OK) {
        rmt_del_channel(*tx);
        *tx = NULL;
        return false;
    }
    return true;
}

/* Gives the pin back. Necessary: while the channel exists the pin is driven,
 * and on this board driving it changes a second indicator that the board had
 * all by itself before this firmware ever touched the pin. */
static void release(rmt_channel_handle_t *tx, rmt_encoder_handle_t *enc) {
    rmt_disable(*tx);
    rmt_del_encoder(*enc);
    rmt_del_channel(*tx);
    *tx = NULL;
    *enc = NULL;
    gpio_reset_pin(PIN);
}

static void led_task(void *arg) {
    rmt_channel_handle_t tx = NULL;
    rmt_encoder_handle_t enc = NULL;
    uint32_t last = 0xffffffffu;

    for (;;) {
        int pct = s_percent;
        if (pct == 0) {
            if (tx != NULL) {
                release(&tx, &enc);
                last = 0xffffffffu; /* a colour set later must be sent again */
            }
            vTaskDelay(pdMS_TO_TICKS(TICK_MS));
            continue;
        }
        if (tx == NULL && !open(&tx, &enc)) {
            ESP_LOGE("led", "cannot drive gpio %d; leaving it alone", PIN);
            s_percent = 0;
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        dongle_led_t state = s_state;
        /* Only from parked: an attach that takes a second should not blink,
         * but a boot-time join or a setup-mode join should blink at once. */
        if (state == DONGLE_LED_CONNECTING && s_previous == DONGLE_LED_DETACHED &&
            esp_timer_get_time() - s_changed_us < CONNECTING_GRACE_US) {
            state = s_previous;
        }
        int r = 0, g = 0, b = 0;
        switch (state) {
        case DONGLE_LED_SETUP:
            b = 255; /* solid: this is where the board stays until told otherwise */
            break;
        case DONGLE_LED_CONNECTING:
            b = 255;
            break;
        case DONGLE_LED_ATTACHED:
            g = 255;
            break;
        case DONGLE_LED_DETACHED:
            /* Yellow rather than amber: at 2 percent the green channel rounds
             * away and an amber LED reads as plain red. */
            r = 255;
            g = 200;
            break;
        default:
            break;
        }

        /* Joining a network blinks, so "working on it" is visibly different
         * from the steady blue of sitting in setup mode. */
        if (state == DONGLE_LED_CONNECTING) {
            int phase = (int)((esp_timer_get_time() / 1000) % BLINK_MS);
            if (phase >= BLINK_MS / 2) {
                pct = 0; /* same channel, black frame: the pin stays owned */
            }
        }

        uint32_t packed =
            ((uint32_t)pct << 24) | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        if (packed != last) {
            last = packed;
            ws_send(tx, enc, (uint8_t)(r * pct / 100), (uint8_t)(g * pct / 100),
                    (uint8_t)(b * pct / 100));
        }
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }
}

void led_init(uint8_t percent) {
    s_percent = percent > 100 ? 100 : percent;
    if (PIN < 0) {
        return;
    }
    xTaskCreate(led_task, "led", 4096, NULL, 3, NULL);
}

void led_state(dongle_led_t state) {
    if (state == s_state) {
        return;
    }
    s_previous = s_state;
    s_state = state;
    s_changed_us = esp_timer_get_time();
}

void led_brightness(uint8_t percent) {
    s_percent = percent > 100 ? 100 : percent;
}
