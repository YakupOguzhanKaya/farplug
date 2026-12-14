#include "setup.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/esp_netif_net_stack.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"

#include "http.h"
#include "wifi.h"

static const char *TAG = "setup";

/* The board's side of the setup network. The host's address comes from the
 * DHCP server below, so nothing has to be typed anywhere. */
static esp_netif_ip_info_t s_ip = {
    .ip = {.addr = ESP_IP4TOADDR(192, 168, 4, 1)},
    .netmask = {.addr = ESP_IP4TOADDR(255, 255, 255, 0)},
    .gw = {.addr = ESP_IP4TOADDR(192, 168, 4, 1)},
};

static esp_netif_t *s_netif;

static void l2_free(void *h, void *buffer) {
    (void)h;
    free(buffer);
}

static esp_err_t netif_transmit(void *h, void *buffer, size_t len) {
    (void)h;
    if (tinyusb_net_send_sync(buffer, (uint16_t)len, NULL, pdMS_TO_TICKS(100)) != ESP_OK) {
        ESP_LOGW(TAG, "frame dropped");
    }
    /* lwIP frees the pbuf once this returns; the driver copied it. */
    return ESP_OK;
}

static esp_err_t netif_receive(void *buffer, uint16_t len, void *ctx) {
    (void)ctx;
    if (s_netif == NULL) {
        return ESP_OK;
    }
    void *copy = malloc(len);
    if (copy == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, buffer, len);
    return esp_netif_receive(s_netif, copy, len, NULL);
}

#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS || CONFIG_TINYUSB_NET_MODE_NCM

/* A locally administered address for the USB side, and a different one for
 * lwIP: they are two ends of the same cable and must not look alike. */
static void make_macs(uint8_t usb[6], uint8_t netif[6]) {
    esp_read_mac(usb, ESP_MAC_WIFI_STA);
    uint8_t first = usb[0];
    memcpy(netif, usb, 6);
    usb[0] = first | 0x02; /* locally administered */
    usb[5] ^= 0x01;        /* and distinct from the netif's */
    netif[0] = first | 0x02;
}

static esp_err_t netif_start(void) {
    uint8_t usb_mac[6];
    uint8_t netif_mac[6];
    make_macs(usb_mac, netif_mac);

    tinyusb_net_config_t net = {
        .on_recv_callback = netif_receive,
    };
    memcpy(net.mac_addr, usb_mac, sizeof(net.mac_addr));

    tinyusb_config_t tusb = TINYUSB_CONFIG_FULL_SPEED(NULL, NULL);
    esp_err_t err = tinyusb_driver_install(&tusb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install: %s", esp_err_to_name(err));
        return err;
    }

    /* After the install, not before: esp_tinyusb copies the default string
     * table over the descriptors at install, so a MAC set earlier is lost and
     * the host refuses the interface with "failed to get mac address". */
    err = tinyusb_net_init(&net);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_net_init: %s", esp_err_to_name(err));
        return err;
    }

    esp_netif_inherent_config_t base = {
        .flags = ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP,
        .ip_info = &s_ip,
        .if_key = "usb",
        .if_desc = "usb setup",
        .route_prio = 10,
    };
    esp_netif_driver_ifconfig_t driver = {
        .handle = (void *)1, /* the USB net driver is a singleton */
        .transmit = netif_transmit,
        .driver_free_rx_buffer = l2_free,
    };
    struct esp_netif_netstack_config stack = {
        .lwip = {
            .init_fn = ethernetif_init,
            .input_fn = ethernetif_input,
        },
    };
    esp_netif_config_t config = {
        .base = &base,
        .driver = &driver,
        .stack = &stack,
    };

    s_netif = esp_netif_new(&config);
    if (s_netif == NULL) {
        ESP_LOGE(TAG, "no netif");
        return ESP_FAIL;
    }
    esp_netif_set_mac(s_netif, netif_mac);
    esp_netif_action_start(s_netif, 0, 0, 0);
    return ESP_OK;
}

#endif

void setup_run(dongle_config_t *cfg) {
#if CONFIG_TINYUSB_NET_MODE_ECM_RNDIS || CONFIG_TINYUSB_NET_MODE_NCM
    ESP_LOGW(TAG, "no Wi-Fi configured: USB setup mode");
    if (netif_start() != ESP_OK) {
        ESP_LOGE(TAG, "setup mode could not start");
        return;
    }
    /* Scanning needs the driver, not a connection. */
    wifi_start();
    http_set_setup(true);
    http_start(cfg);
    ESP_LOGI(TAG, "setup page at http://192.168.4.1/");

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#else
    (void)cfg;
    ESP_LOGE(TAG, "built without USB network support; cannot set up Wi-Fi");
#endif
}
