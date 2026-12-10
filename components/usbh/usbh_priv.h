// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usbh.h"

#define USBH_PRIO_LIB 10
#define USBH_PRIO_MON 8
#define USBH_PRIO_CLASS 7
#define USBH_CORE 1

/* Every USB host task, the class drivers' event loops included, runs on a
 * PSRAM stack: none may write flash (NVS) or hand a stack buffer to DMA. A
 * task started here ends with vTaskDeleteWithCaps(NULL). */
static inline bool usbh_task(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                             TaskHandle_t *out)
{
    return xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, out, USBH_CORE,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
}

/* Interface classes seen on a device, stored in app_dev_t.classes[]. */
#define UC_AUDIO 0x01
#define UC_HID 0x03
#define UC_MSC 0x08
#define UC_HUB 0x09
#define UC_VIDEO 0x0E
#define UC_VENDOR 0xFF

void usbh_lock(void);
void usbh_unlock(void);
/* Device table entry by address, NULL when gone. Call under usbh_lock(). */
app_dev_t *usbh_dev(uint8_t addr);
/* A class module adds what it found on a device (caps PCAP_*); the kind is
 * recomputed from all caps. */
void usbh_dev_update(uint8_t addr, uint32_t caps, app_dev_status_t status, app_dev_reason_t reason);
void usbh_emit(const app_input_t *ev);
void usbh_changed(void);
/* UTF-16LE string descriptor text to UTF-8. */
void usbh_utf16(const uint16_t *w, int n, char *out, size_t cap);

/* Class modules. start() installs the driver once at boot. */
esp_err_t usbh_hid_start(void);
esp_err_t usbh_uvc_start(void);
esp_err_t usbh_uac_start(void);
esp_err_t usbh_msc_start(void);
void usbh_uvc_gone(uint8_t addr);
void usbh_uac_gone(uint8_t addr);
void usbh_msc_gone(uint8_t addr);
void usbh_uac_bus_event(uint8_t addr, bool suspended);

/* Vendor drivers living in the monitor client (its task delivers their
 * transfer callbacks). attach() returns true when it took the device. */
bool usbh_xinput_attach(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t addr,
                        const usb_device_desc_t *dd, const usb_config_desc_t *cfg);
/* detach() runs inside the client callback and only cancels transfers;
 * finish() runs from the monitor loop and returns true once the interface is
 * released, after which the device handle may be closed. */
void usbh_xinput_detach(uint8_t addr);
bool usbh_xinput_finish(uint8_t addr);
bool usbh_xinput_rumble(uint8_t addr, uint8_t strength, uint16_t ms);
void usbh_xinput_tick(void);
bool usbh_midi_attach(usb_host_client_handle_t client, usb_device_handle_t dev, uint8_t addr,
                      const usb_config_desc_t *cfg);
void usbh_midi_detach(uint8_t addr);
bool usbh_midi_finish(uint8_t addr);
bool usbh_hid_rumble(uint8_t addr, uint8_t strength, uint16_t ms);
void usbh_hid_leds(uint8_t addr, uint8_t leds);
