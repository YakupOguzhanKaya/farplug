idf_component_register(
    SRCS "main.c" "wifi.c" "config.c" "http.c" "bridge.c" "gadget.c"
    INCLUDE_DIRS "."
    REQUIRES usbip esp_wifi esp_netif esp_event esp_http_server nvs_flash lwip
)
