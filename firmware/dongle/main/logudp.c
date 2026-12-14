#include "logudp.h"

#include <stdarg.h>
#include <string.h>

#include "esp_log.h"
#include "lwip/sockets.h"

static int s_sock = -1;
static struct sockaddr_in s_dest;
static vprintf_like_t s_prev;

static int udp_vprintf(const char *fmt, va_list ap) {
    char buf[256];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (s_sock >= 0) {
        size_t len = strnlen(buf, sizeof(buf));
        sendto(s_sock, buf, len, 0, (struct sockaddr *)&s_dest, sizeof(s_dest));
    }
    if (s_prev != NULL) {
        s_prev(fmt, copy);
    }
    va_end(copy);
    return n;
}

esp_err_t logudp_start(unsigned port) {
    if (s_sock >= 0) {
        return ESP_OK;
    }
    s_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (s_sock < 0) {
        return ESP_FAIL;
    }
    int broadcast = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));

    memset(&s_dest, 0, sizeof(s_dest));
    s_dest.sin_family = AF_INET;
    s_dest.sin_port = htons((uint16_t)port);
    s_dest.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    s_prev = esp_log_set_vprintf(udp_vprintf);
    return ESP_OK;
}

void logudp_stop(void) {
    if (s_sock < 0) {
        return;
    }
    esp_log_set_vprintf(s_prev);
    s_prev = NULL;
    close(s_sock);
    s_sock = -1;
}
