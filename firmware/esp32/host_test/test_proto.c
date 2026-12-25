/* Wire-format checks for the portable codec. The offsets asserted here are the
 * ones the Linux kernel uses, and the same ones crates/usbip asserts on the
 * server side. */
#include <stdio.h>
#include <string.h>

#include "descriptors.h"
#include "usbip_proto.h"

static int failures;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static void sample_export(usbip_export_t *e, const char *busid) {
    static const usbip_interface_t ifaces[] = {{0xff, 0, 0}};
    memset(e, 0, sizeof(*e));
    snprintf(e->path, sizeof(e->path), "/sys/devices/esp32/usb1/1-1");
    snprintf(e->busid, sizeof(e->busid), "%s", busid);
    e->device.busnum = 1;
    e->device.devnum = 7;
    e->device.speed = USBIP_SPEED_FULL;
    e->device.vendor_id = 0x10c4;
    e->device.product_id = 0xea60;
    e->device.bcd_device = 0x0100;
    e->device.configuration_value = 1;
    e->device.num_configurations = 1;
    e->device.num_interfaces = 1;
    e->interfaces = ifaces;
}

static void device_field_offsets(void) {
    usbip_export_t e;
    uint8_t buf[USBIP_DEVICE_LEN];
    sample_export(&e, "usb");
    usbip_encode_device(buf, &e);

    CHECK(sizeof(buf) == 312);
    CHECK(memcmp(buf + 256, "usb", 4) == 0);
    CHECK(usbip_get_u32(buf + 288) == 1);
    CHECK(usbip_get_u32(buf + 292) == 7);
    CHECK(usbip_get_u32(buf + 296) == USBIP_SPEED_FULL);
    CHECK(usbip_get_u16(buf + 300) == 0x10c4);
    CHECK(usbip_get_u16(buf + 302) == 0xea60);
    CHECK(buf[311] == 1);
}

static void devlist_layout(void) {
    usbip_export_t e;
    uint8_t buf[512];
    sample_export(&e, "usb");
    size_t len = usbip_encode_devlist(buf, sizeof(buf), &e, 1);

    CHECK(len == USBIP_OP_HEADER_LEN + 4 + USBIP_DEVICE_LEN + 4);
    CHECK(usbip_get_u16(buf) == USBIP_VERSION);
    CHECK(usbip_op_code(buf) == OP_REP_DEVLIST);
    CHECK(usbip_op_status(buf) == USBIP_STATUS_OK);
    CHECK(usbip_get_u32(buf + 8) == 1);

    usbip_device_t d;
    char path[USBIP_PATH_LEN];
    char busid[USBIP_BUSID_LEN];
    usbip_decode_device(buf + 12, &d, path, busid);
    CHECK(strcmp(busid, "usb") == 0);
    CHECK(d.vendor_id == 0x10c4);
    CHECK(strcmp(path, "/sys/devices/esp32/usb1/1-1") == 0);
}

static void empty_devlist(void) {
    uint8_t buf[64];
    size_t len = usbip_encode_devlist(buf, sizeof(buf), NULL, 0);
    CHECK(len == USBIP_OP_HEADER_LEN + 4);
    CHECK(usbip_get_u32(buf + 8) == 0);
}

static void import_layout(void) {
    usbip_export_t e;
    uint8_t buf[512];
    sample_export(&e, "usb");

    size_t ok = usbip_encode_import(buf, sizeof(buf), &e, USBIP_STATUS_OK);
    CHECK(ok == USBIP_OP_HEADER_LEN + USBIP_DEVICE_LEN);
    CHECK(usbip_op_code(buf) == OP_REP_IMPORT);
    CHECK(usbip_op_status(buf) == USBIP_STATUS_OK);

    size_t refused = usbip_encode_import(buf, sizeof(buf), &e, USBIP_STATUS_NO_DEVICE);
    CHECK(refused == USBIP_OP_HEADER_LEN);
    CHECK(usbip_op_status(buf) == USBIP_STATUS_NO_DEVICE);
}

static void submit_decode(void) {
    uint8_t in[USBIP_CMD_HEADER_LEN] = {0};
    usbip_put_u32(in, CMD_SUBMIT);
    usbip_put_u32(in + 4, 9);
    usbip_put_u32(in + 8, 0x00010002);
    usbip_put_u32(in + 12, USBIP_DIR_OUT);
    usbip_put_u32(in + 16, 2);
    usbip_put_u32(in + 20, USBIP_URB_DIR_IN);
    usbip_put_u32(in + 24, 64);
    in[40] = 0x80; /* GET_DESCRIPTOR setup byte */

    usbip_submit_t s;
    usbip_decode_submit(in, &s);
    CHECK(s.seqnum == 9);
    CHECK(s.devid == 0x00010002);
    CHECK(s.ep == 2);
    CHECK(s.flags == USBIP_URB_DIR_IN);
    CHECK(s.length == 64);
    CHECK(s.setup[0] == 0x80);
}

static void ret_submit_layout(void) {
    uint8_t buf[64];
    size_t len = usbip_encode_ret_submit(buf, sizeof(buf), 5, 0, true, (const uint8_t *)"abc",
                                         3);
    CHECK(len == 48 + 3);
    CHECK(usbip_get_u32(buf) == RET_SUBMIT);
    CHECK(usbip_get_u32(buf + 4) == 5);
    CHECK((int32_t)usbip_get_u32(buf + 20) == 0);
    CHECK(usbip_get_u32(buf + 24) == 3);
    CHECK(memcmp(buf + 48, "abc", 3) == 0);

    len = usbip_encode_ret_submit(buf, sizeof(buf), 6, -32, false, NULL, 0);
    CHECK(len == 48);
    CHECK((int32_t)usbip_get_u32(buf + 20) == -32);
    CHECK(usbip_get_u32(buf + 24) == 0);

    len = usbip_encode_ret_unlink(buf, sizeof(buf), 12, 0);
    CHECK(len == 48);
    CHECK(usbip_get_u32(buf) == RET_UNLINK);
    CHECK(usbip_get_u32(buf + 4) == 12);
}

static void bulk_only_endpoints(void) {
    static const uint8_t config[] = {
        9, 2, 48, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 2, 0x08, 0x06, 0x50, 0,
        7, 5, 0x81, 2, 0x00, 0x04, 0,
        7, 5, 0x02, 2, 0x00, 0x04, 0,
        9, 4, 1, 0, 1, 0x03, 0x00, 0x00, 0,
        7, 5, 0x83, 3, 8, 0, 10,
    };
    usb_config_info_t info;
    CHECK(usb_parse_config(config, sizeof(config), &info));
    CHECK(info.n_endpoints == 3);
    CHECK(info.endpoints[0].bulk_only && info.endpoints[0].interface == 0);
    CHECK(info.endpoints[1].bulk_only && info.endpoints[1].interface == 0);
    CHECK(!info.endpoints[2].bulk_only && info.endpoints[2].interface == 1);
}

static void bot_command(uint8_t cbw[31], uint32_t length, bool in) {
    memset(cbw, 0, 31);
    memcpy(cbw, "USBC", 4);
    for (int i = 0; i < 4; i++) {
        cbw[8 + i] = (uint8_t)(length >> (8 * i));
    }
    cbw[12] = in ? 0x80 : 0;
}

static void bot_zero_length_packets(void) {
    uint8_t cbw[31];
    uint32_t left = 99;
    uint32_t out = 99;

    /* One sector, delivered in full: the next thing the host reads is status. */
    bot_command(cbw, 512, true);
    CHECK(usb_bot_command(cbw, sizeof(cbw), &left, &out) && left == 512);
    CHECK(!usb_bot_needs_zlp(&left, 512, 64));
    CHECK(left == 0);
    CHECK(!usb_bot_needs_zlp(&left, 13, 64));

    /* An odd number of sectors ends on half a SuperSpeed packet. */
    bot_command(cbw, 2560, true);
    CHECK(usb_bot_command(cbw, sizeof(cbw), &left, &out));
    (void)usb_bot_needs_zlp(&left, 2048, 64);
    CHECK(!usb_bot_needs_zlp(&left, 512, 64));

    /* The device had less than the host asked for. */
    bot_command(cbw, 4096, true);
    CHECK(usb_bot_command(cbw, sizeof(cbw), &left, &out));
    CHECK(usb_bot_needs_zlp(&left, 512, 64));
    bot_command(cbw, 252, true);
    CHECK(usb_bot_command(cbw, sizeof(cbw), &left, &out));
    CHECK(!usb_bot_needs_zlp(&left, 36, 64)); /* already a short packet */

    bot_command(cbw, 0x01020304, false);
    CHECK(usb_bot_command(cbw, sizeof(cbw), &left, &out) && left == 0);
    CHECK(out == 0x01020304);
    bot_command(cbw, 0x01020304, true);
    CHECK(usb_bot_command(cbw, sizeof(cbw), &left, &out) && left == 0x01020304);
    CHECK(out == 0);

    left = 7;
    CHECK(!usb_bot_command(cbw, 30, &left, &out));
    cbw[0] = 'X';
    CHECK(!usb_bot_command(cbw, sizeof(cbw), &left, &out));
    CHECK(left == 7);
}

int main(void) {
    device_field_offsets();
    devlist_layout();
    empty_devlist();
    import_layout();
    submit_decode();
    ret_submit_layout();
    bulk_only_endpoints();
    bot_zero_length_packets();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("all wire-format checks passed\n");
    return 0;
}
