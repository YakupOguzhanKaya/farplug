/* A USB/IP server with a fake device behind it, for testing the protocol
 * against the real `usbip` client without any hardware.
 *
 * The fake device is a CP210x-shaped vendor device (0x10c4:0xea60) with one
 * bulk OUT endpoint and one bulk IN endpoint; whatever is written to OUT comes
 * back on IN. Enough for `usbip list`, `usbip attach`, `lsusb`, and a bulk
 * round-trip through /dev/ttyUSB* or a raw endpoint test.
 *
 * It behaves like hardware where that matters to the protocol: a read on the
 * IN endpoint waits until there is data, completions arrive from another
 * thread, and a second client is refused while one is attached. A vendor
 * request (0x40, 0xee) unplugs the device under the session.
 *
 * usage: mock_device [port] [busid]
 */
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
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

/* --- the fake device ----------------------------------------------------- */

#define MAX_PENDING 16

typedef struct {
    uint32_t seqnum;
    size_t length;
} pending_in_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
static usbip_session_t *g_owner;
static uint8_t g_echo[USBIP_MAX_TRANSFER];
static size_t g_echo_len;
static pending_in_t g_pending[MAX_PENDING];
static size_t g_pending_count;
static bool g_unplug;

/* Answers a control request; returns the status, fills data and *actual. */
static int32_t fake_control(const usbip_submit_t *urb, uint8_t *data, size_t *actual) {
    uint8_t bm = urb->setup[0];
    uint8_t req = urb->setup[1];
    uint16_t w_length = (uint16_t)(urb->setup[6] | (urb->setup[7] << 8));
    bool in = (bm & USB_SETUP_DEVICE_TO_HOST) != 0;
    *actual = 0;

    /* A class request a real device would answer: MSC's GET_MAX_LUN. Class
     * and vendor requests are otherwise stalled, which is what most of them
     * get from a device that does not know them either. */
    if (req == 0xfe && (bm & 0x60) == 0x20) {
        if (in && w_length > 0) {
            data[0] = 0;
            *actual = 1;
        }
        return 0;
    }
    if ((bm & 0x60) != 0) {
        return -32;
    }
    switch (req) {
    case 6: /* GET_DESCRIPTOR */
        if (!in) {
            return -32;
        }
        get_descriptor(urb->setup, data, urb->length, actual);
        if (*actual == 0) {
            return -32;
        }
        if (*actual > w_length) {
            *actual = w_length;
        }
        return 0;
    case 8: /* GET_CONFIGURATION */
        if (in) {
            data[0] = 1;
            *actual = 1;
        }
        return 0;
    case 9:  /* SET_CONFIGURATION */
    case 11: /* SET_INTERFACE */
    case 1:  /* CLEAR_FEATURE */
    case 3:  /* SET_FEATURE */
        return 0;
    case 0: /* GET_STATUS */
        if (in) {
            data[0] = 0;
            data[1] = 0;
            *actual = 2;
        }
        return 0;
    case 10: /* GET_INTERFACE */
        if (in) {
            data[0] = 0;
            *actual = 1;
        }
        return 0;
    default:
        return -32;
    }
}

/* Hands queued data to waiting reads, oldest first. Runs on its own thread so
 * completions reach the session from outside the reader, as they do from the
 * USB task on the board. */
static void *device_thread(void *arg) {
    (void)arg;
    static uint8_t out[USBIP_MAX_TRANSFER];
    pthread_mutex_lock(&g_lock);
    for (;;) {
        pthread_cond_wait(&g_wake, &g_lock);
        if (g_unplug) {
            g_unplug = false;
            if (g_owner != NULL) {
                usbip_session_abort(g_owner);
            }
            continue;
        }
        while (g_owner != NULL && g_pending_count > 0 && g_echo_len > 0) {
            pending_in_t p = g_pending[0];
            memmove(g_pending, g_pending + 1, (g_pending_count - 1) * sizeof(g_pending[0]));
            g_pending_count--;
            size_t n = p.length < g_echo_len ? p.length : g_echo_len;
            memcpy(out, g_echo, n);
            g_echo_len -= n;
            memmove(g_echo, g_echo + n, g_echo_len);
            usbip_session_complete(g_owner, p.seqnum, 0, out, n);
        }
    }
    return NULL;
}

static bool fake_claim(void *ctx, usbip_session_t *s) {
    (void)ctx;
    pthread_mutex_lock(&g_lock);
    bool ok = g_owner == NULL;
    if (ok) {
        g_owner = s;
        g_echo_len = 0;
        g_pending_count = 0;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

static void fake_release(void *ctx, usbip_session_t *s) {
    (void)ctx;
    pthread_mutex_lock(&g_lock);
    if (g_owner == s) {
        g_owner = NULL;
        g_pending_count = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

static int32_t fake_submit(void *ctx, usbip_session_t *s, const usbip_submit_t *urb,
                           const uint8_t *data) {
    (void)ctx;
    static uint8_t reply[USBIP_MAX_TRANSFER];

    if (urb->ep == 0) {
        if (urb->setup[0] == 0x40 && urb->setup[1] == 0xee) {
            pthread_mutex_lock(&g_lock);
            g_unplug = true;
            pthread_cond_signal(&g_wake);
            pthread_mutex_unlock(&g_lock);
            return 0; /* never answered: the device is gone */
        }
        size_t actual = 0;
        int32_t status = fake_control(urb, reply, &actual);
        usbip_session_complete(s, urb->seqnum, status, reply, actual);
        return 0;
    }

    pthread_mutex_lock(&g_lock);
    int32_t status = 0;
    if (urb->direction == USBIP_DIR_OUT && urb->ep == 1) {
        size_t n = urb->length;
        if (n > sizeof(g_echo) - g_echo_len) {
            n = sizeof(g_echo) - g_echo_len;
        }
        memcpy(g_echo + g_echo_len, data, n);
        g_echo_len += n;
        pthread_cond_signal(&g_wake);
    } else if (urb->direction == USBIP_DIR_IN && urb->ep == 2) {
        if (g_pending_count == MAX_PENDING) {
            status = -USBIP_ENOMEM;
        } else {
            g_pending[g_pending_count++] = (pending_in_t){urb->seqnum, urb->length};
            pthread_cond_signal(&g_wake);
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    } else {
        status = -32;
    }
    pthread_mutex_unlock(&g_lock);

    if (status != 0) {
        return status;
    }
    usbip_session_complete(s, urb->seqnum, 0, NULL, urb->length);
    return 0;
}

static void fake_cancel(void *ctx, usbip_session_t *s, uint32_t seqnum) {
    (void)ctx;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_pending_count; i++) {
        if (g_pending[i].seqnum == seqnum) {
            memmove(&g_pending[i], &g_pending[i + 1],
                    (g_pending_count - i - 1) * sizeof(g_pending[0]));
            g_pending_count--;
            if (g_owner == s) {
                usbip_session_complete(s, seqnum, -USBIP_ECONNRESET, NULL, 0);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static const usbip_backend_t backend = {
    .describe = fake_describe,
    .claim = fake_claim,
    .release = fake_release,
    .submit = fake_submit,
    .cancel = fake_cancel,
};

/* --- connections --------------------------------------------------------- */

typedef struct {
    int fd; /* first: io_read_full and io_write_full read it as an int */
    pthread_mutex_t write_lock;
    const char *busid;
} conn_t;

static void conn_lock(void *ctx) {
    pthread_mutex_lock(&((conn_t *)ctx)->write_lock);
}

static void conn_unlock(void *ctx) {
    pthread_mutex_unlock(&((conn_t *)ctx)->write_lock);
}

static void conn_shutdown(void *ctx) {
    shutdown(((conn_t *)ctx)->fd, SHUT_RDWR);
}

static void *serve_thread(void *arg) {
    conn_t *c = arg;
    uint8_t *scratch = malloc(USBIP_MAX_TRANSFER);
    usbip_session_t *session = calloc(1, sizeof(*session));
    if (scratch != NULL && session != NULL) {
        *session = (usbip_session_t){
            .io = {.read_full = io_read_full,
                   .write_full = io_write_full,
                   .lock = conn_lock,
                   .unlock = conn_unlock,
                   .shutdown = conn_shutdown,
                   .ctx = c},
            .backend = &backend,
            .backend_ctx = NULL,
            .busid = c->busid,
            .scratch = scratch,
            .max_transfer = USBIP_MAX_TRANSFER,
        };
        usbip_serve(session);
    }
    close(c->fd);
    pthread_mutex_destroy(&c->write_lock);
    free(scratch);
    free(session);
    free(c);
    fprintf(stderr, "mock_device: client gone\n");
    return NULL;
}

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

    pthread_t device;
    pthread_create(&device, NULL, device_thread, NULL);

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

        conn_t *c = calloc(1, sizeof(*c));
        if (c == NULL) {
            close(fd);
            continue;
        }
        c->fd = fd;
        c->busid = busid;
        pthread_mutex_init(&c->write_lock, NULL);
        pthread_t t;
        if (pthread_create(&t, NULL, serve_thread, c) != 0) {
            close(fd);
            free(c);
            continue;
        }
        pthread_detach(t);
    }
}
