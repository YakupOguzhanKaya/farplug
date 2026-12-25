# The USB/IP wire format and both roles (server session, client), shared by the
# ESP32 projects and compiled directly by the host tests.
#
# Nothing here includes ESP-IDF headers: the same sources build for Linux, so
# the protocol is tested against the real usbip tools before hardware exists.
idf_component_register(
    SRCS "usbip_proto.c" "session.c" "client.c" "descriptors.c" "mirror.c"
    INCLUDE_DIRS "."
)
