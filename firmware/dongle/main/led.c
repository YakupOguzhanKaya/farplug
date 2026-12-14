#include "led.h"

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
#define PULSE_MS 1600

static volatile dongle_led_t s_state = DONGLE_LED_OFF;
static volatile uint8_t s_percent = CONFIG_DONGLE_LED_BRIGHTNESS;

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
            ESP_LOGW("led", "gpio: frame did not finish");
            break;
        }
    }
}

bool led_send(int gpio, uint8_t r, uint8_t g, uint8_t b) {
    if (gpio < 0 || gpio > 48) {
        return false;
    }
    rmt_channel_handle_t tx = NULL;
    rmt_tx_channel_config_t cfg = {
        .gpio_num = gpio,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RES_HZ,
        .mem_block_symbols = 48,
        .trans_queue_depth = 1,
    };
    if (rmt_new_tx_channel(&cfg, &tx) != ESP_OK) {
        ESP_LOGW("led", "gpio %d: no channel", gpio);
        return false;
    }
    rmt_encoder_handle_t enc = NULL;
    rmt_copy_encoder_config_t enc_cfg;
    if (rmt_new_copy_encoder(&enc_cfg, &enc) != ESP_OK || rmt_enable(tx) != ESP_OK) {
        rmt_del_channel(tx);
        ESP_LOGW("led", "gpio %d: encoder refused", gpio);
        return false;
    }
    ws_send(tx, enc, r, g, b);
    rmt_disable(tx);
    rmt_del_encoder(enc);
    rmt_del_channel(tx);
    return true;
}

/* A frame is only sent when the colour changes, so a steady state costs
 * nothing; the animation changes it every tick. */
static void led_task(void *arg) {
    rmt_channel_handle_t tx = NULL;
    rmt_encoder_handle_t enc = NULL;
    rmt_tx_channel_config_t cfg = {
        .gpio_num = PIN,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RES_HZ,
        .mem_block_symbols = 48,
        .trans_queue_depth = 1,
    };
    rmt_copy_encoder_config_t enc_cfg; /* the config type is empty */
    if (rmt_new_tx_channel(&cfg, &tx) != ESP_OK || rmt_new_copy_encoder(&enc_cfg, &enc) != ESP_OK ||
        rmt_enable(tx) != ESP_OK) {
        ESP_LOGE("led", "cannot drive gpio %d, the LED stays dark", PIN);
        vTaskDelete(NULL);
        return;
    }

    uint32_t last = 0xffffffffu;
    for (;;) {
        dongle_led_t state = s_state;
        int pct = s_percent;

        int r = 0, g = 0, b = 0;
        switch (state) {
        case DONGLE_LED_SETUP:
            b = 200;
            break;
        case DONGLE_LED_CONNECTING:
            b = 255;
            break;
        case DONGLE_LED_ATTACHED:
            g = 255;
            break;
        case DONGLE_LED_DETACHED:
            r = 255;
            g = 90;
            break;
        default:
            break;
        }

        /* Breathing, so "waiting" does not look like "done". */
        if (state == DONGLE_LED_SETUP || state == DONGLE_LED_CONNECTING) {
            int phase = (int)((esp_timer_get_time() / 1000) % PULSE_MS);
            int up = phase < PULSE_MS / 2 ? phase : PULSE_MS - phase;
            /* Never down to nothing: a dim LED breathing to 1% looks broken. */
            pct = pct * (30 + (up * 70) / (PULSE_MS / 2)) / 100;
        }

        uint32_t packed = ((uint32_t)pct << 24) | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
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
    s_state = state;
}

void led_brightness(uint8_t percent) {
    s_percent = percent > 100 ? 100 : percent;
}
