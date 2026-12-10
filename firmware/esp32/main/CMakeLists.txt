# session.c and usbip_proto.c are deliberately free of ESP-IDF includes: the
# same files are compiled by the host tests in ../host_test.
idf_component_register(
    SRCS "main.c" "net.c" "usbdev.c" "session.c" "usbip_proto.c"
    INCLUDE_DIRS "."
    REQUIRES usb esp_wifi esp_netif esp_event nvs_flash lwip
)
