/* USB/IP wire format, byte-compatible with Linux `usbip`/`usbipd`.
 *
 * Two phases share one TCP connection: the operation phase (device list and
 * import, 8-byte headers) and then, once an import is accepted, the data phase
 * (48-byte headers carrying URBs). All integers are big-endian.
 *
 * This file has no ESP-IDF dependencies on purpose: the same code is built
 * into the firmware and into the host-side mock in ../host_test.
 *
 * The layouts here mirror crates/usbip in the farplug server, which is the
 * tested reference for both directions.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define USBIP_VERSION 0x0111u
#define USBIP_DEFAULT_PORT 3240

#define OP_REQ_DEVLIST 0x8005u
#define OP_REP_DEVLIST 0x0005u
#define OP_REQ_IMPORT 0x8003u
#define OP_REP_IMPORT 0x0003u
/* farplug's own extension: what a server knows beyond the device list. Stock
 * peers never send it. */
#define OP_REQ_INFO 0x8f01u
#define OP_REP_INFO 0x0f01u

#define USBIP_BUSID_LEN 32
#define USBIP_PATH_LEN 256
#define USBIP_DEVICE_LEN (USBIP_PATH_LEN + USBIP_BUSID_LEN + 24)
#define USBIP_OP_HEADER_LEN 8
#define USBIP_CMD_HEADER_LEN 48

/* Data phase commands. */
#define CMD_SUBMIT 1u
#define CMD_UNLINK 2u
#define RET_SUBMIT 3u
#define RET_UNLINK 4u

/* URB direction as the client sends it. */
#define USBIP_DIR_OUT 0u
#define USBIP_DIR_IN 1u

/* transfer_flags bit the Linux client sets on IN transfers. */
#define USBIP_URB_DIR_IN 0x0200u

/* bmRequestType bit 7: device-to-host, i.e. the setup stage carries data. */
#define USB_SETUP_DEVICE_TO_HOST 0x80u

/* Reply status field values. */
#define USBIP_STATUS_OK 0u
#define USBIP_STATUS_NOT_AVAILABLE 1u
#define USBIP_STATUS_DEVICE_BUSY 2u
#define USBIP_STATUS_DEVICE_ERROR 3u
#define USBIP_STATUS_NO_DEVICE 4u
#define USBIP_STATUS_ERROR 5u

/* URB statuses travel as Linux errno values. newlib (ESP-IDF) and macOS number
 * several of them differently, so the platform's <errno.h> is never used on
 * the wire. */
#define USBIP_ENOENT 2
#define USBIP_EIO 5
#define USBIP_ENOMEM 12
#define USBIP_ENODEV 19
#define USBIP_EINVAL 22
#define USBIP_EPIPE 32
#define USBIP_EPROTO 71
#define USBIP_EOVERFLOW 75
#define USBIP_EOPNOTSUPP 95
#define USBIP_ECONNRESET 104
#define USBIP_ESHUTDOWN 108
#define USBIP_ETIMEDOUT 110

/* usbip speed encoding. */
#define USBIP_SPEED_UNKNOWN 0u
#define USBIP_SPEED_LOW 1u
#define USBIP_SPEED_FULL 2u
#define USBIP_SPEED_HIGH 3u

/* Anything larger is a corrupt length, not a real transfer. */
#define USBIP_MAX_TRANSFER (1u << 20)

/* number_of_packets for a transfer that is not isochronous. The kernel writes
 * 0xffffffff; farplug's own peers have always written 0, and both are read as
 * "not ISO". */
#define USBIP_NOP_NON_ISO 0xffffffffu
#define USBIP_ISO_DESC_LEN 16

typedef struct {
    uint32_t busnum;
    uint32_t devnum;
    uint32_t speed;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t bcd_device;
    uint8_t class;
    uint8_t subclass;
    uint8_t protocol;
    uint8_t configuration_value;
    uint8_t num_configurations;
    uint8_t num_interfaces;
} usbip_device_t;

typedef struct {
    uint8_t class;
    uint8_t subclass;
    uint8_t protocol;
} usbip_interface_t;

/* One entry of a device-list reply. */
typedef struct {
    usbip_device_t device;
    const usbip_interface_t *interfaces; /* device.num_interfaces entries */
    char path[USBIP_PATH_LEN];
    char busid[USBIP_BUSID_LEN];
} usbip_export_t;

/* A decoded CMD_SUBMIT. */
typedef struct {
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
    uint32_t flags;
    uint32_t length;
    uint32_t start_frame;
    uint32_t number_of_packets;
    uint32_t interval;
    uint8_t setup[8];
} usbip_submit_t;

/* Header fields shared by every data-phase message. */
typedef struct {
    uint32_t command;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
} usbip_cmd_header_t;

void usbip_put_u16(uint8_t *p, uint16_t v);
void usbip_put_u32(uint8_t *p, uint32_t v);
uint16_t usbip_get_u16(const uint8_t *p);
uint32_t usbip_get_u32(const uint8_t *p);

void usbip_put_op_header(uint8_t *out, uint16_t code, uint32_t status);
uint16_t usbip_op_code(const uint8_t header[USBIP_OP_HEADER_LEN]);
uint32_t usbip_op_status(const uint8_t header[USBIP_OP_HEADER_LEN]);
bool usbip_op_version_ok(const uint8_t header[USBIP_OP_HEADER_LEN]);

/* Encodes one 312-byte device record into out. */
void usbip_encode_device(uint8_t *out, const usbip_export_t *e);
/* Decodes one 312-byte device record; false if the strings are unterminated. */
bool usbip_decode_device(const uint8_t *in, usbip_device_t *device, char *path,
                         char *busid);

/* Writes a full OP_REP_DEVLIST into out; returns its length. */
size_t usbip_encode_devlist(uint8_t *out, size_t cap, const usbip_export_t *devices,
                            size_t count);
/* Writes an OP_REP_IMPORT, with the device record when accepted. */
size_t usbip_encode_import(uint8_t *out, size_t cap, const usbip_export_t *device,
                           uint32_t status);

/* Writes a whole OP_REP_INFO, JSON included; returns its length, 0 if it does
 * not fit. */
size_t usbip_encode_info(uint8_t *out, size_t cap, const char *json, size_t json_len);

/* Decodes the 48-byte header of a data-phase message. */
void usbip_decode_cmd_header(const uint8_t in[USBIP_CMD_HEADER_LEN],
                             usbip_cmd_header_t *h);
/* Decodes a CMD_SUBMIT header (the one carrying a URB). */
void usbip_decode_submit(const uint8_t in[USBIP_CMD_HEADER_LEN], usbip_submit_t *s);

/* Writes a RET_SUBMIT header; `data` follows it when `in` and len > 0. */
size_t usbip_encode_ret_submit(uint8_t *out, size_t cap, uint32_t seqnum,
                               int32_t status, bool in, const uint8_t *data,
                               size_t len);
/* Writes a RET_UNLINK header (always 48 bytes). */
size_t usbip_encode_ret_unlink(uint8_t *out, size_t cap, uint32_t seqnum,
                               int32_t status);

/* Writes a CMD_SUBMIT header (the payload of an OUT transfer follows it). */
size_t usbip_encode_submit(uint8_t out[USBIP_CMD_HEADER_LEN], const usbip_submit_t *s);

/* One entry of an isochronous transfer's per-packet report. 16 bytes on the
 * wire, after the payload. */
typedef struct {
    uint32_t offset;
    uint32_t length;        /* what the host asked for */
    uint32_t actual_length; /* what came back */
    int32_t status;
} usbip_iso_desc_t;

void usbip_encode_iso_desc(uint8_t out[USBIP_ISO_DESC_LEN], const usbip_iso_desc_t *d);
void usbip_decode_iso_desc(const uint8_t in[USBIP_ISO_DESC_LEN], usbip_iso_desc_t *d);

/* Decoded RET_SUBMIT: what the server reports for one URB. */
typedef struct {
    uint32_t seqnum;
    int32_t status;
    uint32_t actual;
    uint32_t number_of_packets;
} usbip_ret_t;

void usbip_decode_ret_submit(const uint8_t in[USBIP_CMD_HEADER_LEN], usbip_ret_t *r);
