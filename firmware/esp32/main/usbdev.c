#include "usbdev.h"

#include <errno.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_host.h"

#include "usbip_proto.h"

static const char *TAG = "usbdev";

/* A mass-storage driver asks for URBs this large; anything bigger is refused
 * rather than truncated. */
#define MAX_TRANSFER_PSRAM (128 * 1024)
#define MAX_TRANSFER_INTERNAL (16 * 1024)
#define MAX_INTERFACES 8
#define TRANSFER_TIMEOUT_MS 10000

static usb_host_client_handle_t s_client;
static usb_device_handle_t s_device;
static SemaphoreHandle_t s_transfer_done;
static SemaphoreHandle_t s_lock; /* serialises transfers and descriptor reads */
static usb_transfer_t *s_transfer;
static uint8_t *s_scratch;
static size_t s_scratch_size;

/* Snapshot of the attached device, rebuilt when one is (un)plugged. */
static SemaphoreHandle_t s_snapshot_lock;
static bool s_present;
static usbip_export_t s_export;
static usbip_interface_t s_ifaces[MAX_INTERFACES];
static uint8_t s_dev_addr;

/* Work parked by the event callback for the event task to do. */
#define ACT_OPEN 0x01u
#define ACT_CLOSE 0x02u
static volatile uint32_t s_actions;
static volatile uint8_t s_pending_addr;

static void transfer_cb(usb_transfer_t *transfer) {
    (void)transfer;
    BaseType_t higher = pdFALSE;
    xSemaphoreGiveFromISR(s_transfer_done, &higher);
    if (higher == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static void take_snapshot(usb_device_handle_t dev) {
    const usb_device_desc_t *dd = NULL;
    const usb_config_desc_t *cd = NULL;

    if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK ||
        usb_host_get_active_config_descriptor(dev, &cd) != ESP_OK) {
        ESP_LOGW(TAG, "no descriptors yet, the client will see an empty port");
        return;
    }

    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    memset(&s_export, 0, sizeof(s_export));
    s_export.device.busnum = 1;
    s_export.device.devnum = 2;
    s_export.device.speed = USBIP_SPEED_FULL;
    s_export.device.vendor_id = dd->idVendor;
    s_export.device.product_id = dd->idProduct;
    s_export.device.bcd_device = dd->bcdDevice;
    s_export.device.class = dd->bDeviceClass;
    s_export.device.subclass = dd->bDeviceSubClass;
    s_export.device.protocol = dd->bDeviceProtocol;
    s_export.device.configuration_value = cd->bConfigurationValue;
    s_export.device.num_configurations = dd->bNumConfigurations;
    snprintf(s_export.path, sizeof(s_export.path), "/sys/devices/esp32/usb1/1-1");
    snprintf(s_export.busid, sizeof(s_export.busid), "usb");

    /* Walk the configuration descriptor for the interface classes; the client
     * shows them in `usbip list`. */
    uint8_t n = 0;
    const uint8_t *p = (const uint8_t *)cd;
    size_t total = cd->wTotalLength;
    for (size_t off = 0; off + 2 <= total && n < MAX_INTERFACES;) {
        uint8_t len = p[off];
        if (len < 2) {
            break;
        }
        if (p[off + 1] == 0x04) { /* INTERFACE */
            s_ifaces[n].class = p[off + 5];
            s_ifaces[n].subclass = p[off + 6];
            s_ifaces[n].protocol = p[off + 7];
            n++;
        }
        off += len;
    }
    s_export.device.num_interfaces = n;
    s_export.interfaces = s_ifaces;
    s_present = true;
    xSemaphoreGive(s_snapshot_lock);

    ESP_LOGI(TAG, "device %04x:%04x, %u interface(s)", dd->idVendor, dd->idProduct, n);
}

static void claim_interfaces(usb_device_handle_t dev) {
    const usb_config_desc_t *cd = NULL;
    if (usb_host_get_active_config_descriptor(dev, &cd) != ESP_OK) {
        return;
    }
    const uint8_t *p = (const uint8_t *)cd;
    size_t total = cd->wTotalLength;
    for (size_t off = 0; off + 2 <= total;) {
        uint8_t len = p[off];
        if (len < 2) {
            break;
        }
        if (p[off + 1] == 0x04) {
            /* Claiming every interface lets the client use any of them; a
             * failure here means the kernel already has the device, which
             * cannot happen because we are its only driver. */
            esp_err_t err = usb_host_interface_claim(s_client, dev, p[off + 2], p[off + 3]);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "claim interface %u: %s", p[off + 2], esp_err_to_name(err));
            }
        }
        off += len;
    }
}

static void handle_new_device(uint8_t addr) {
    if (s_device != NULL) {
        ESP_LOGW(TAG, "a device is already attached, ignoring %u", addr);
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = usb_host_device_open(s_client, addr, &s_device);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open %u: %s", addr, esp_err_to_name(err));
        s_device = NULL;
        xSemaphoreGive(s_lock);
        return;
    }
    s_dev_addr = addr;
    claim_interfaces(s_device);
    take_snapshot(s_device);
    xSemaphoreGive(s_lock);
}

static void handle_device_gone(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_device != NULL) {
        usb_host_device_close(s_client, s_device);
        s_device = NULL;
    }
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    s_present = false;
    xSemaphoreGive(s_snapshot_lock);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "device unplugged");
}

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg) {
    (void)arg;
    /* Callbacks run inside usb_host_client_handle_events() and must not block,
     * so they only record what happened; the event task opens and closes the
     * device once the callback has returned. */
    switch (msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        s_pending_addr = msg->new_dev.address;
        s_actions |= ACT_OPEN;
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        s_actions |= ACT_CLOSE;
        break;
    default:
        break;
    }
}

static _Noreturn void usb_event_task(void *arg) {
    (void)arg;
    usb_host_client_config_t cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {.client_event_callback = client_event_cb, .callback_arg = NULL},
    };
    ESP_ERROR_CHECK(usb_host_client_register(&cfg, &s_client));

    for (;;) {
        usb_host_client_handle_events(s_client, portMAX_DELAY);
        if (s_actions & ACT_OPEN) {
            s_actions &= ~ACT_OPEN;
            handle_new_device(s_pending_addr);
        }
        if (s_actions & ACT_CLOSE) {
            s_actions &= ~ACT_CLOSE;
            handle_device_gone();
        }
    }
}

static bool backend_describe(void *ctx, usbip_export_t *out) {
    (void)ctx;
    bool present;
    xSemaphoreTake(s_snapshot_lock, portMAX_DELAY);
    present = s_present;
    if (present) {
        *out = s_export;
        out->interfaces = s_ifaces;
    }
    xSemaphoreGive(s_snapshot_lock);
    return present;
}

/* Maps an ESP-IDF transfer status onto the errno the client expects. */
static int32_t status_to_errno(usb_transfer_status_t status) {
    switch (status) {
    case USB_TRANSFER_STATUS_COMPLETED:
        return 0;
    case USB_TRANSFER_STATUS_STALL:
        return -EPIPE;
    case USB_TRANSFER_STATUS_TIMED_OUT:
        return -ETIMEDOUT;
    default:
        return -EIO;
    }
}

static int backend_transfer(void *ctx, const usbip_submit_t *urb, uint8_t *data, size_t cap,
                            size_t *actual, int32_t *status) {
    (void)ctx;
    (void)cap;
    *actual = 0;
    *status = 0;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(TRANSFER_TIMEOUT_MS)) != pdTRUE) {
        return -1;
    }
    if (s_device == NULL) {
        xSemaphoreGive(s_lock);
        return -1;
    }

    bool in = urb->direction == USBIP_DIR_IN;
    esp_err_t err;
    size_t payload = urb->length;

    if (urb->ep == 0) {
        /* Control: the host stack wants the setup packet in front of the data,
         * while USB/IP carries it in the message header. */
        if (payload + 8 > s_transfer->data_buffer_size) {
            xSemaphoreGive(s_lock);
            *status = -EINVAL;
            return 0;
        }
        memcpy(s_transfer->data_buffer, urb->setup, 8);
        if (!in && payload > 0) {
            memcpy(s_transfer->data_buffer + 8, data, payload);
        }
        s_transfer->num_bytes = 8 + payload;
        err = usb_host_transfer_submit_control(s_client, s_transfer);
    } else {
        if (payload > s_transfer->data_buffer_size) {
            xSemaphoreGive(s_lock);
            *status = -EINVAL;
            return 0;
        }
        if (!in && payload > 0) {
            memcpy(s_transfer->data_buffer, data, payload);
        }
        s_transfer->bEndpointAddress = (uint8_t)(urb->ep | (in ? 0x80 : 0x00));
        s_transfer->num_bytes = (int)payload;
        err = usb_host_transfer_submit(s_transfer);
    }

    if (err != ESP_OK) {
        xSemaphoreGive(s_lock);
        *status = -EIO;
        ESP_LOGW(TAG, "submit: %s", esp_err_to_name(err));
        return 0;
    }

    if (xSemaphoreTake(s_transfer_done, pdMS_TO_TICKS(TRANSFER_TIMEOUT_MS)) != pdTRUE) {
        xSemaphoreGive(s_lock);
        *status = -ETIMEDOUT;
        return 0;
    }

    *status = status_to_errno(s_transfer->status);
    size_t moved = s_transfer->actual_num_bytes < 0 ? 0 : (size_t)s_transfer->actual_num_bytes;
    if (urb->ep == 0) {
        moved = moved > 8 ? moved - 8 : 0;
    }
    if (moved > payload) {
        moved = payload;
    }
    if (in && moved > 0 && *status == 0) {
        memcpy(data, s_transfer->data_buffer + (urb->ep == 0 ? 8 : 0), moved);
    }
    *actual = *status == 0 ? moved : 0;

    xSemaphoreGive(s_lock);
    return 0;
}

static const usbip_backend_t s_backend = {
    .describe = backend_describe,
    .transfer = backend_transfer,
};

const usbip_backend_t *usbdev_backend(void) {
    return &s_backend;
}

uint8_t *usbdev_scratch(void) {
    return s_scratch;
}

size_t usbdev_scratch_size(void) {
    return s_scratch_size;
}

esp_err_t usbdev_init(void) {
    s_lock = xSemaphoreCreateMutex();
    s_snapshot_lock = xSemaphoreCreateMutex();
    s_transfer_done = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_snapshot_lock == NULL || s_transfer_done == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* The payload buffer and the transfer buffer both live in PSRAM when the
     * board has it; a Super Mini's 2 MB is enough for 128 KB each. */
    s_scratch_size = MAX_TRANSFER_PSRAM;
    s_scratch = heap_caps_malloc(s_scratch_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_scratch == NULL) {
        s_scratch_size = MAX_TRANSFER_INTERNAL;
        s_scratch = heap_caps_malloc(s_scratch_size, MALLOC_CAP_8BIT);
    }
    if (s_scratch == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = usb_host_transfer_alloc(s_scratch_size + 8, 0, &s_transfer);
    if (err != ESP_OK) {
        return err;
    }
    s_transfer->callback = transfer_cb;
    s_transfer->context = NULL;
    s_transfer->timeout_ms = TRANSFER_TIMEOUT_MS;

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        return err;
    }

    xTaskCreate(usb_event_task, "usb_events", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "USB host up, buffer %zu bytes", s_scratch_size);
    return ESP_OK;
}
