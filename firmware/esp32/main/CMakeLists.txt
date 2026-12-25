idf_component_register(
    SRCS "main.c" "net.c" "usbdev.c" "ota.c"
    INCLUDE_DIRS "."
    REQUIRES usbip usb esp_wifi esp_netif esp_event nvs_flash lwip mdns esp_http_server app_update
)
