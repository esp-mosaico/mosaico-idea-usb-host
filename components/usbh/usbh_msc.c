// SPDX-License-Identifier: Apache-2.0
// Mass storage: the first FAT drive is mounted read/write at USBH_DRIVE_PATH.
// USB Host never formats a drive; an unreadable file system is reported instead.
#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "usbh_priv.h"

static const char *TAG = "usbh_msc";

typedef struct {
    bool connect;
    uint8_t addr;
    msc_host_device_handle_t h;
} ev_t;

static struct {
    QueueHandle_t q;
    SemaphoreHandle_t lock;
    msc_host_device_handle_t dev;
    msc_host_vfs_handle_t vfs;
    uint8_t addr;
    uint8_t install_addr; /* being installed or failed to install, so the driver reports no removal; 0 once gone */
    usbh_drive_info_t info;
    SemaphoreHandle_t io; /* recursive: held around file calls, and to unmount */
    atomic_bool mounted;
} s;

static void msc_cb(const msc_host_event_t *event, void *arg)
{
    (void)arg;
    ev_t ev = {0};
    if (event->event == MSC_DEVICE_CONNECTED) {
        ev.connect = true;
        ev.addr = event->device.address;
    } else if (event->event == MSC_DEVICE_DISCONNECTED) {
        ev.h = event->device.handle;
    } else {
        return;
    }
    if (xQueueSend(s.q, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "MSC queue full: dropped event");
    }
}

static void mount(uint8_t addr)
{
    if (s.dev) {
        ESP_LOGW(TAG, "a drive is already mounted; ignoring addr %u", addr);
        usbh_dev_update(addr, PCAP_DRIVE, PDS_UNSUPPORTED, PDR_DRIVER);
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.info.state = PDRV_MOUNTING;
    s.info.gen++;
    s.install_addr = addr;
    xSemaphoreGive(s.lock);
    const int64_t started = esp_timer_get_time();
    msc_host_device_handle_t dev;
    esp_err_t err = msc_host_install_device(addr, &dev);
    const int64_t installed = esp_timer_get_time();
    ESP_LOGI(TAG, "mount addr %u install %lld ms: %s", addr,
             (long long)((installed - started) / 1000), esp_err_to_name(err));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "install device %u: %s", addr, esp_err_to_name(err));
        xSemaphoreTake(s.lock, portMAX_DELAY);
        /* usbh_msc_gone() cleared install_addr if the drive left during the install */
        s.info.state = s.install_addr == addr ? PDRV_ERROR : PDRV_NONE;
        s.info.gen++;
        xSemaphoreGive(s.lock);
        usbh_dev_update(addr, PCAP_DRIVE, PDS_ERROR, PDR_DRIVER);
        return;
    }
    msc_host_device_info_t info;
    char name[24] = "";
    if (msc_host_get_device_info(dev, &info) == ESP_OK) {
        uint16_t w[MSC_STR_DESC_SIZE];
        int n = 0;
        for (; n < MSC_STR_DESC_SIZE && info.iProduct[n]; n++) {
            w[n] = (uint16_t)info.iProduct[n];
        }
        usbh_utf16(w, n, name, sizeof(name));
    }
    const esp_vfs_fat_mount_config_t mc = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 0,
    };
    msc_host_vfs_handle_t vfs;
    const int64_t register_started = esp_timer_get_time();
    err = msc_host_vfs_register(dev, USBH_DRIVE_PATH, &mc, &vfs);
    const int64_t registered = esp_timer_get_time();
    ESP_LOGI(TAG, "mount addr %u register %lld ms: %s", addr,
             (long long)((registered - register_started) / 1000), esp_err_to_name(err));
    uint64_t total = 0, free_b = 0;
    if (err == ESP_OK) {
        const int64_t info_started = esp_timer_get_time();
        esp_err_t info_err = esp_vfs_fat_info(USBH_DRIVE_PATH, &total, &free_b);
        ESP_LOGI(TAG, "mount addr %u free-info %lld ms: %s (total %lld ms)", addr,
                 (long long)((esp_timer_get_time() - info_started) / 1000), esp_err_to_name(info_err),
                 (long long)((esp_timer_get_time() - started) / 1000));
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    s.dev = dev;
    s.addr = addr;
    s.install_addr = 0;
    s.vfs = err == ESP_OK ? vfs : NULL;
    strlcpy(s.info.name, name, sizeof(s.info.name));
    s.info.total_mb = (uint32_t)(total >> 20);
    s.info.free_mb = (uint32_t)(free_b >> 20);
    s.info.state = err == ESP_OK ? PDRV_READY : PDRV_UNSUPPORTED;
    s.info.gen++;
    atomic_store(&s.mounted, err == ESP_OK);
    xSemaphoreGive(s.lock);
    ESP_LOGI(TAG, "drive addr %u '%s': %s, %lu/%lu MB free", addr, name, esp_err_to_name(err),
             (unsigned long)s.info.free_mb, (unsigned long)s.info.total_mb);
    usbh_dev_update(addr, PCAP_DRIVE, err == ESP_OK ? PDS_READY : PDS_UNSUPPORTED,
                    err == ESP_OK ? PDR_NONE : PDR_FILESYSTEM);
}

static void unmount(msc_host_device_handle_t h)
{
    if (!s.dev || s.dev != h) {
        msc_host_uninstall_device(h);
        return;
    }
    /* a call on a drive that is gone fails within a transfer */
    atomic_store(&s.mounted, false);
    xSemaphoreTakeRecursive(s.io, portMAX_DELAY);
    xSemaphoreTake(s.lock, portMAX_DELAY);
    msc_host_vfs_handle_t vfs = s.vfs;
    msc_host_device_handle_t dev = s.dev;
    s.vfs = NULL;
    s.dev = NULL;
    memset(&s.info.name, 0, sizeof(s.info.name));
    s.info.total_mb = s.info.free_mb = 0;
    s.info.state = PDRV_NONE;
    s.info.gen++;
    xSemaphoreGive(s.lock);
    if (vfs) {
        msc_host_vfs_unregister(vfs);
    }
    if (dev) {
        msc_host_uninstall_device(dev);
    }
    xSemaphoreGiveRecursive(s.io);
    ESP_LOGI(TAG, "drive removed");
}

void usbh_msc_gone(uint8_t addr)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (!s.dev && s.install_addr == addr) {
        s.install_addr = 0;
        /* a mount() still running reports the outcome itself */
        if (s.info.state != PDRV_MOUNTING) {
            s.info.state = PDRV_NONE;
            s.info.gen++;
        }
    }
    xSemaphoreGive(s.lock);
}

static void msc_task(void *arg)
{
    (void)arg;
    for (;;) {
        ev_t ev;
        if (xQueueReceive(s.q, &ev, portMAX_DELAY)) {
            if (ev.connect) {
                mount(ev.addr);
            } else {
                unmount(ev.h);
            }
        }
    }
}

static void driver_task(void *arg)
{
    while (msc_host_handle_events(portMAX_DELAY) == ESP_OK) {
    }
    vTaskDeleteWithCaps(NULL);
}

esp_err_t usbh_msc_start(void)
{
    s.q = xQueueCreate(16, sizeof(ev_t));
    s.lock = xSemaphoreCreateMutex();
    s.io = xSemaphoreCreateRecursiveMutex();
    /* mounting reads the FAT, and an unplug unmounts it: several KB deep */
    if (!s.q || !s.lock || !s.io || !usbh_task(msc_task, "usbh_msc", 8192, NULL, USBH_PRIO_CLASS, NULL)) {
        return ESP_ERR_NO_MEM;
    }
    const msc_host_driver_config_t cfg = {
        .create_backround_task = false,
        .callback = msc_cb,
        .callback_arg = NULL,
    };
    esp_err_t err = msc_host_install(&cfg);
    if (err == ESP_OK && !usbh_task(driver_task, "msc_drv", 4096, NULL, USBH_PRIO_CLASS, NULL)) {
        err = ESP_ERR_NO_MEM;
    }
    return err;
}

void usbh_drive_info(usbh_drive_info_t *out)
{
    if (!s.lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    *out = s.info;
    xSemaphoreGive(s.lock);
}

bool usbh_drive_begin(void)
{
    if (!s.io) {
        return false;
    }
    xSemaphoreTakeRecursive(s.io, portMAX_DELAY);
    return atomic_load(&s.mounted);
}

void usbh_drive_end(void)
{
    if (s.io) {
        xSemaphoreGiveRecursive(s.io);
    }
}
