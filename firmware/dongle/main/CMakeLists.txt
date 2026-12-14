idf_component_register(
    SRCS "main.c" "wifi.c" "config.c" "http.c" "bridge.c" "gadget.c" "console.c" "logudp.c" "logring.c" "setup.c" "led.c"
    INCLUDE_DIRS "."
    REQUIRES usbip esp_wifi esp_netif esp_event esp_http_server nvs_flash lwip
    PRIV_REQUIRES esp_driver_rmt esp_timer
)

# TinyUSB exposes the class-driver interface (usbd_class_driver_t,
# usbd_app_driver_get_cb, usbd_edpt_*) only through a private header, so the
# path is added by hand for the one file that brings its own class driver.
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_SOURCE_DIR}/managed_components/espressif__tinyusb/src/device")
