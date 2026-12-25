#include "logring.h"

#include <stdarg.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define LOG_RING_SIZE 4096

static char s_ring[LOG_RING_SIZE];
static size_t s_head; /* next byte to write */
static size_t s_used;
static SemaphoreHandle_t s_lock;
static vprintf_like_t s_prev;

static int ring_vprintf(const char *fmt, va_list ap) {
    char line[192];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(line, sizeof(line), fmt, ap);

    size_t len = strnlen(line, sizeof(line));
    if (s_lock != NULL && xSemaphoreTake(s_lock, 0) == pdTRUE) {
        for (size_t i = 0; i < len; i++) {
            s_ring[s_head] = line[i];
            s_head = (s_head + 1) % LOG_RING_SIZE;
            if (s_used < LOG_RING_SIZE) {
                s_used++;
            }
        }
        xSemaphoreGive(s_lock);
    }

    if (s_prev != NULL) {
        s_prev(fmt, copy);
    }
    va_end(copy);
    return n;
}

void logring_start(void) {
    if (s_lock != NULL) {
        return;
    }
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return;
    }
    s_prev = esp_log_set_vprintf(ring_vprintf);
}

size_t logring_take(char *buf, size_t cap) {
    if (s_lock == NULL || cap == 0) {
        return 0;
    }
    size_t written = 0;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return 0;
    }
    size_t start = (s_head + LOG_RING_SIZE - s_used) % LOG_RING_SIZE;
    while (s_used > 0 && written + 1 < cap) {
        buf[written++] = s_ring[start];
        start = (start + 1) % LOG_RING_SIZE;
        s_used--;
    }
    buf[written] = 0;
    xSemaphoreGive(s_lock);
    return written;
}
