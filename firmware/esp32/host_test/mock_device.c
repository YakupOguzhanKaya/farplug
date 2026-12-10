/* A USB/IP server with a fake device behind it, for testing the protocol
 * against the real `usbip` client without any hardware.
 *
 * The fake device is a CP210x-shaped vendor device (0x10c4:0xea60) with one
 * bulk OUT endpoint and one bulk IN endpoint; whatever is written to OUT comes
 * back on IN. Enough for `usbip list`, `usbip attach`, `lsusb`, and a bulk
 * round-trip through /dev/ttyUSB* or a raw endpoint test.
 *
 * usage: mock_device [port] [busid]
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "session.h"
#include "usbip_proto.h"

#define VID 0x10c4
#define PID 0xea60

static const uint8_t device_desc[18] = {
    18, 0x01,       /* bLength, DEVICE */
    0x00, 0x02,     /* bcdUSB 2.00 */
    0xff,           /* bDeviceClass: vendor specific */
    0x00, 0x00,     /* subclass, protocol */
    64,             /* bMaxPacketSize0 */
    VID & 0xff, VID >> 8,
    PID & 0xff, PID >> 8,
    0x00, 0x01,     /* bcdDevice 1.00 */
    1, 2, 3,        /* iManufacturer, iProduct, iSerialNumber */
    1,              /* bNumConfigurations */
};

static const uint8_t config_desc[] = {
    /* CONFIGURATION */
    9, 0x02, 9 + 9 + 7 + 7, 0x00, 1, 1, 0x00, 0x80, 50,
    /* INTERFACE: vendor specific, two bulk endpoints */
    9, 0x04, 0, 0, 2, 0xff, 0x00, 0x00, 0,
    /* ENDPOINT 1 OUT */
    7, 0x05, 0x01, 0x02, 64, 0, 0,
    /* ENDPOINT 2 IN */
    7, 0x05, 0x82, 0x02, 64, 0, 0,
};

static uint8_t echo_buf[USBIP_MAX_TRANSFER];
static size_t echo_len;
static bool g_absent;

static int io_read_full(void *ctx, void *buf, size_t len) {
    int fd = *(int *)ctx;
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int io_write_full(void *ctx, const void *buf, size_t len) {
    int fd = *(int *)ctx;
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static bool fake_describe(void *ctx, usbip_export_t *out) {
    static const usbip_interface_t ifaces[] = {{0xff, 0x00, 0x00}};
    (void)ctx;

    /* "absent" simulates an unplugged board, for testing the empty device
     * list and the refused import. */
    if (g_absent) {
        return false;
    }

    out->device.busnum = 1;
    out->device.devnum = 2;
    out->device.speed = USBIP_SPEED_FULL;
    out->device.vendor_id = VID;
    out->device.product_id = PID;
    out->device.bcd_device = 0x0100;
    out->device.class = 0xff;
    out->device.subclass = 0;
    out->device.protocol = 0;
    out->device.configuration_value = 1;
    out->device.num_configurations = 1;
    out->device.num_interfaces = 1;
    out->interfaces = ifaces;
    snprintf(out->path, sizeof(out->path), "/sys/devices/esp32/usb1/1-1");
    snprintf(out->busid, sizeof(out->busid), "usb");
    return true;
}

/* Answer a GET_DESCRIPTOR; false means stall. */
static void get_descriptor(const uint8_t setup[8], uint8_t *data, size_t cap,
                           size_t *actual) {
    uint8_t type = setup[3]; /* wValue high byte */
    uint8_t index = setup[2]; /* wValue low byte */
    const uint8_t *src = NULL;
    size_t len = 0;
    static uint8_t str[128];

    switch (type) {
    case 0x01:
        src = device_desc;
        len = sizeof(device_desc);
        break;
    case 0x02:
        src = config_desc;
        len = sizeof(config_desc);
        break;
    case 0x03: {
        static const char *const strings[] = {NULL, "farplug", "esp32 usb",
                                              "0001"};
        if (index >= 1 && index <= 3) {
            size_t n = strlen(strings[index]);
            if (n > 62) {
                n = 62;
            }
            str[0] = (uint8_t)(2 + 2 * n);
            str[1] = 0x03;
            for (size_t i = 0; i < n; i++) {
                str[2 + 2 * i] = (uint8_t)strings[index][i];
                str[3 + 2 * i] = 0;
            }
            src = str;
            len = 2 + 2 * n;
        } else if (index == 0) {
            /* LANGID list: en-US. */
            str[0] = 4;
            str[1] = 0x03;
            str[2] = 0x09;
            str[3] = 0x04;
            src = str;
            len = 4;
        }
        break;
    }
    default:
        break;
    }

    if (src == NULL) {
        *actual = 0;
        return;
    }
    if (len > cap) {
        len = cap;
    }
    memcpy(data, src, len);
    *actual = len;
}

static int fake_transfer(void *ctx, const usbip_submit_t *urb, uint8_t *data, size_t cap,
                         size_t *actual, int32_t *status) {
    (void)ctx;
    *actual = 0;
    *status = 0;

    if (urb->ep == 0) {
        uint8_t bm = urb->setup[0];
        uint8_t req = urb->setup[1];
        uint16_t w_length = (uint16_t)(urb->setup[6] | (urb->setup[7] << 8));
        bool in = (bm & USB_SETUP_DEVICE_TO_HOST) != 0;

        /* A class request a real device would answer: MSC's GET_MAX_LUN.
         * Class and vendor requests are otherwise stalled, which is what most
         * of them get from a device that does not know them either. */
        if (req == 0xfe && (bm & 0x60) == 0x20) {
            if (in && w_length > 0) {
                data[0] = 0;
                *actual = 1;
            }
            return 0;
        }
        if ((bm & 0x60) != 0) {
            *status = -32;
            return 0;
        }
        switch (req) {
        case 6: /* GET_DESCRIPTOR */
            if (!in) {
                *status = -32;
                break;
            }
            get_descriptor(urb->setup, data, cap, actual);
            if (*actual == 0) {
                *status = -32;
            } else if (*actual > w_length) {
                *actual = w_length;
            }
            break;
        case 8: /* GET_CONFIGURATION */
            if (in) {
                data[0] = 1;
                *actual = 1;
            }
            break;
        case 9: /* SET_CONFIGURATION */
        case 11: /* SET_INTERFACE */
        case 1:  /* CLEAR_FEATURE */
        case 3:  /* SET_FEATURE */
            break;
        case 0: /* GET_STATUS */
            if (in) {
                data[0] = 0;
                data[1] = 0;
                *actual = 2;
            }
            break;
        case 10: /* GET_INTERFACE */
            if (in) {
                data[0] = 0;
                *actual = 1;
            }
            break;
        default:
            *status = -32;
            break;
        }
        return 0;
    }

    if (urb->direction == USBIP_DIR_OUT) {
        if (urb->ep == 1) {
            echo_len = urb->length < sizeof(echo_buf) ? urb->length : sizeof(echo_buf);
            memcpy(echo_buf, data, echo_len);
            *actual = urb->length;
        } else {
            *status = -32;
        }
        return 0;
    }

    if (urb->ep == 2) {
        size_t n = urb->length < echo_len ? urb->length : echo_len;
        memcpy(data, echo_buf, n);
        echo_len -= n;
        memmove(echo_buf, echo_buf + n, echo_len);
        *actual = n;
    } else {
        *status = -32;
    }
    return 0;
}

static const usbip_backend_t backend = {
    .describe = fake_describe,
    .transfer = fake_transfer,
};

int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : USBIP_DEFAULT_PORT;
    const char *busid = argc > 2 ? argv[2] : "usb";
    g_absent = argc > 3 && strcmp(argv[3], "absent") == 0;

    signal(SIGPIPE, SIG_IGN);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        perror("socket");
        return 1;
    }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    if (listen(lfd, 4) < 0) {
        perror("listen");
        return 1;
    }
    fprintf(stderr, "mock_device: %s on 127.0.0.1:%d\n", busid, port);

    uint8_t *scratch = malloc(USBIP_MAX_TRANSFER + USBIP_CMD_HEADER_LEN);
    if (scratch == NULL) {
        return 1;
    }

    for (;;) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            return 1;
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        fprintf(stderr, "mock_device: client connected\n");

        usbip_session_t session = {
            .io = {.read_full = io_read_full, .write_full = io_write_full, .ctx = &fd},
            .backend = &backend,
            .backend_ctx = NULL,
            .busid = busid,
            .scratch = scratch,
            .max_transfer = USBIP_MAX_TRANSFER,
        };
        usbip_serve(&session);

        close(fd);
        fprintf(stderr, "mock_device: client gone\n");
    }
}
