// SPDX-License-Identifier: Apache-2.0
#include <stdatomic.h>

#include "app_display.h"
#include "esp_heap_caps.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "iris_ota_support.h"
#include "nvs_flash.h"
#include "app_audio.h"
#include "app_cam.h"
#include "app_gsp.h"
#include "app_lib.h"
#include "app_net.h"
#include "app_pics.h"
#include "app_screen.h"
#include "app_store.h"
#include "ui_bundle.h"

static const char *TAG = "usb_host";

static void alloc_failed(size_t size, uint32_t caps, const char *function)
{
    static atomic_flag busy = ATOMIC_FLAG_INIT;
    if (xPortInIsrContext() || atomic_flag_test_and_set(&busy)) {
        return;
    }
    ESP_LOGW(TAG, "%s(%u, caps 0x%lx) failed; PSRAM %u free, %u largest; internal %u free, %u largest", function,
             (unsigned)size, (unsigned long)caps, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    atomic_flag_clear(&busy);
}

static esp_err_t capture_gsp_frame(uint16_t *dst, uint32_t timeout_ms, void *ctx)
{
    (void)ctx;
    return app_gsp_snapshot(dst, timeout_ms);
}

void app_main(void)
{
    heap_caps_register_failed_alloc_callback(alloc_failed);
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS init returned %s; erasing and reinitializing", esp_err_to_name(nvs_err));
        ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_err);
    /* Recovery must remain reachable even when the UI bundle cannot be loaded. */
    iris_ota_support_start();
    app_gsp_boot_mark("iris");
    /* Start network services and the configured Iris control link before
     * other initialization can stall boot. Iris does not own the host port. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_net_start());
    app_gsp_boot_mark("net");

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    app_gsp_boot_mark("panel");
    esp_gsp_handle_t ui = NULL;
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &ui));
    app_gsp_boot_mark("gsp");
    /* The library is optional: without the NAND the apps that save say so. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_store_mount());
    app_gsp_boot_mark("store");
    ESP_ERROR_CHECK(app_pics_start());
    ESP_ERROR_CHECK(app_lib_start());
    ESP_ERROR_CHECK(app_cam_start());
    app_gsp_boot_mark("cam");
    ESP_ERROR_CHECK(app_audio_start());
    app_gsp_boot_mark("audio");
    ESP_ERROR_CHECK(app_gsp_start(ui));
    app_gsp_boot_mark("ui+usb");
    const app_screen_config_t screen_cfg = {
        .width = 480,
        .height = 480,
        .default_quality = 92,
        .capture = capture_gsp_frame,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_screen_start(&screen_cfg));
    app_gsp_boot_mark("screen");
}
