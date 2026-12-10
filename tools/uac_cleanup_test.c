// SPDX-License-Identifier: Apache-2.0
#ifndef UAC_PM_TEST
// The runner inserts the real dependency's device-open failure block below.
// Cleanup spies free their allocations so ASan observes the original UAF.
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
typedef void *usb_device_handle_t;
typedef struct {
    unsigned magic;
} uac_device_t;
typedef struct {
    void *ringbuf;
    uac_device_t *parent;
} uac_iface_t;
static struct {
    void *client_handle;
} driver;
static void *s_uac_driver_placeholder;
#define s_uac_driver (&driver)

static char calls[8];
static unsigned count, rings, interfaces, devices, handles;
static void *expected_ring, *expected_handle;
static uac_iface_t *expected_iface;
static uac_device_t *expected_device;

static void record(char operation)
{
    assert(count + 1 < sizeof(calls));
    calls[count++] = operation;
    calls[count] = 0;
}

static void vRingbufferDelete(void *ring)
{
    assert(ring && ring == expected_ring && rings == 0);
    ++rings;
    record('R');
    free(ring);
}

static esp_err_t uac_host_interface_delete(uac_iface_t *iface)
{
    assert(iface && iface == expected_iface && interfaces == 0);
    assert(iface->parent == expected_device && iface->parent->magic == 0x5522);
    ++interfaces;
    record('I');
    free(iface);
    return 0;
}

static esp_err_t _uac_host_device_delete(uac_device_t *device)
{
    assert(device && device == expected_device && devices == 0);
    assert(device->magic == 0x5522);
    ++devices;
    record('D');
    free(device);
    return 0;
}

static esp_err_t usb_host_device_close(void *client, usb_device_handle_t handle)
{
    assert(client == driver.client_handle && handle == expected_handle && handles == 0);
    ++handles;
    record('C');
    return 0;
}

static esp_err_t cleanup(uac_iface_t *uac_iface, bool new_device, uac_device_t *uac_device,
                         usb_device_handle_t dev_hdl, esp_err_t ret)
{
    goto fail;
#include "uac_cleanup.inc"

static void scenario(unsigned which, esp_err_t result)
{
    // The real failure path has no interface, an interface with no ringbuffer,
    // or an interface with a ringbuffer. Test ownership flags independently.
    const unsigned shape = which % 3;
    const bool new_device = !!((which / 3) & 1);
    const bool opened_usb = !!((which / 6) & 1);
    const bool has_iface = shape != 0, has_ring = shape == 2;
    count = rings = interfaces = devices = handles = 0;
    calls[0] = 0;
    expected_device = malloc(sizeof(*expected_device));
    assert(expected_device);
    expected_device->magic = 0x5522;
    expected_iface = has_iface ? calloc(1, sizeof(*expected_iface)) : NULL;
    expected_ring = has_ring ? malloc(32) : NULL;
    assert(!has_iface || expected_iface);
    assert(!has_ring || expected_ring);
    if (has_iface) {
        expected_iface->parent = expected_device;
        expected_iface->ringbuf = expected_ring;
    }
    expected_handle = opened_usb ? &s_uac_driver_placeholder : NULL;
    driver.client_handle = &driver;
    assert(cleanup(expected_iface, new_device, expected_device, expected_handle, result) == result);
    assert(rings == (unsigned)has_ring && interfaces == (unsigned)has_iface);
    assert(devices == (unsigned)new_device && handles == (unsigned)opened_usb);
    char expected[8] = {0};
    if (has_ring) strcat(expected, "R");
    if (has_iface) strcat(expected, "I");
    if (new_device) strcat(expected, "D");
    if (opened_usb) strcat(expected, "C");
    assert(!strcmp(calls, expected));
    if (!new_device) {
        // A failed logical-interface open must leave its existing physical
        // device alive for other interfaces which already use it.
        assert(expected_device->magic == 0x5522);
        free(expected_device);
    }
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        scenario((unsigned)strtoul(argv[1], NULL, 10), 0x106);
        return 0;
    }
    const esp_err_t errors[] = {0x101, 0x106, 0x108};
    for (unsigned error = 0; error < sizeof(errors) / sizeof(errors[0]); ++error) {
        for (unsigned which = 0; which < 12; ++which) {
            scenario(which, errors[error]);
        }
    }
    puts("PASS actual UAC device-open cleanup: 36 ownership/error scenarios");
    return 0;
}
#else
/* Exact reusable-wrapper functions are inserted by test_uac_cleanup.py. */
#include "uvc_fixture.h"
#include "usbh_audio.h"

#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_NO_MEM 0x101
#define UAC_FREQ_NUM_MAX 8
#define MALLOC_CAP_SPIRAM 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(x) (x)
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) assert(++*(x)==1)
#define portEXIT_CRITICAL(x) assert(--*(x)==0)
typedef int portMUX_TYPE;
typedef void *SemaphoreHandle_t;
typedef void *QueueHandle_t;
typedef struct {
    uint8_t sample_freq_type, channels, subframe_size, bit_resolution;
    uint32_t sample_freq_lower, sample_freq_upper, sample_freq[UAC_FREQ_NUM_MAX];
} uac_host_dev_alt_param_t;
typedef struct {
    uint8_t channels, bit_resolution;
    uint32_t sample_freq, flags;
} uac_host_stream_config_t;
typedef struct {
    bool active, ready, queued, present;
    uac_host_stream_config_t config;
    unsigned starts, stops, suspends, resumes, reads, writes;
} fake_device_t;
typedef fake_device_t *uac_host_device_handle_t;

#include "uac_pm_state.inc"

static fake_device_t mic_driver, spk_driver;
static bool in_bus_callback, lock_available=true;
static esp_err_t suspend_error, resume_error;
static unsigned mutex_calls;
static int xSemaphoreTake(void *sem, unsigned timeout)
{
    (void)sem; (void)timeout;
    assert(!in_bus_callback);
    mutex_calls++;
    return lock_available;
}
static void xSemaphoreGive(void *sem) { (void)sem; }
static const char *esp_err_to_name(esp_err_t err) { (void)err; return "fixture"; }
static void *heap_caps_malloc(size_t bytes, unsigned caps) { (void)caps; return malloc(bytes); }
static esp_err_t uac_host_device_start(uac_host_device_handle_t h, const uac_host_stream_config_t *config)
{
    assert(!in_bus_callback && h && h->present);
    h->starts++;
    /* This is the pinned driver's ACTIVE/READY early return. */
    if (h->active || h->ready) return ESP_OK;
    h->config=*config; h->active=h->queued=true;
    return ESP_OK;
}
static esp_err_t uac_host_device_stop(uac_host_device_handle_t h)
{
    assert(!in_bus_callback && h);
    h->stops++; h->active=h->ready=h->queued=false;
    return ESP_OK;
}
static esp_err_t uac_host_device_suspend(uac_host_device_handle_t h)
{
    assert(!in_bus_callback && h && h->present);
    h->suspends++;
    if (suspend_error) return suspend_error;
    h->active=h->queued=false; h->ready=true;
    return ESP_OK;
}
static esp_err_t uac_host_device_resume(uac_host_device_handle_t h)
{
    assert(!in_bus_callback && h && h->present && h->ready);
    h->resumes++;
    if (resume_error) return resume_error;
    h->ready=false; h->active=h->queued=true;
    return ESP_OK;
}
static esp_err_t uac_host_device_write(uac_host_device_handle_t h, uint8_t *data, uint32_t n, uint32_t timeout)
{
    (void)data; (void)n; (void)timeout;
    h->writes++;
    return h->present && h->active && h->queued ? ESP_OK : ESP_ERR_INVALID_STATE;
}
static esp_err_t uac_host_device_read(uac_host_device_handle_t h, uint8_t *data, uint32_t n,
                                      uint32_t *got, uint32_t timeout)
{
    (void)timeout; h->reads++;
    if (!h->present || !h->active || !h->queued) return ESP_ERR_INVALID_STATE;
    memset(data,0,n); *got=n; return ESP_OK;
}

#include "uac_pm_functions.inc"

static void reset_pm(bool mic_started, bool spk_started)
{
    memset(&s_status,0,sizeof(s_status));
    mic_driver=(fake_device_t){.present=true,.active=mic_started,.queued=mic_started};
    spk_driver=(fake_device_t){.present=true,.active=spk_started,.queued=spk_started};
    s_mic=(side_t){.name="mic",.lock=(void *)1,.h=&mic_driver,.addr=1,.epoch=1,
        .started=mic_started,.rate=mic_started?32000:0,.ch=mic_started?1:0,.sub=mic_started?2:0};
    s_spk=(side_t){.name="spk",.lock=(void *)2,.h=&spk_driver,.addr=1,.epoch=1,
        .started=spk_started,.rate=spk_started?44100:0,.ch=spk_started?2:0,.sub=spk_started?2:0};
    mic_driver.config=(uac_host_stream_config_t){.sample_freq=32000,.channels=1,.bit_resolution=16};
    spk_driver.config=(uac_host_stream_config_t){.sample_freq=44100,.channels=2,.bit_resolution=24};
    lock_available=true; suspend_error=resume_error=0; mutex_calls=0;
    publish_locked(&s_mic); publish_locked(&s_spk);
}
static void notify_bus(bool suspended)
{
    in_bus_callback=true;
    usbh_uac_bus_event(1,suspended);
    in_bus_callback=false;
    if (suspended) mic_driver.queued=spk_driver.queued=false;
}
static void bus_resume_rearms_only_owned_streams(void)
{
    reset_pm(true,true);
    uac_host_stream_config_t selected=spk_driver.config;
    notify_bus(true);
    int16_t pcm[8]={0}; size_t got=99;
    assert(usbh_spk_write(pcm,sizeof(pcm),20)==ESP_ERR_TIMEOUT);
    assert(usbh_mic_read(pcm,sizeof(pcm),&got,20)==ESP_ERR_TIMEOUT && !got);
    assert(!spk_driver.writes && !mic_driver.reads);
    recover_side(&s_mic); recover_side(&s_spk);
    assert(!mic_driver.suspends && !spk_driver.suspends);
    notify_bus(false);
    recover_side(&s_mic); recover_side(&s_spk);
    assert(mic_driver.queued && spk_driver.queued);
    assert(mic_driver.suspends==1 && mic_driver.resumes==1);
    assert(spk_driver.suspends==1 && spk_driver.resumes==1);
    assert(!mic_driver.starts && !spk_driver.starts && !spk_driver.stops);
    assert(!memcmp(&selected,&spk_driver.config,sizeof(selected)));
    assert(s_mic.rate==32000 && s_mic.ch==1 && s_spk.rate==44100 && s_spk.ch==2);
    assert(usbh_spk_write(pcm,sizeof(pcm),20)==ESP_OK);
    assert(usbh_mic_read(pcm,sizeof(pcm),&got,20)==ESP_OK && got==sizeof(pcm));
    notify_bus(false); recover_side(&s_mic); recover_side(&s_spk);
    assert(mic_driver.resumes==1 && spk_driver.resumes==1);
    assert(mutex_calls > 0);
}
static void stopped_gone_and_replaced_sessions_stay_stopped(void)
{
    reset_pm(false,true);
    notify_bus(true);
    stop_side(&s_spk);
    notify_bus(false);
    recover_side(&s_mic); recover_side(&s_spk);
    assert(!mic_driver.resumes && !spk_driver.resumes && !s_spk.started);
    reset_pm(true,true);
    notify_bus(true);
    usbh_uac_gone(1);
    notify_bus(false);
    recover_side(&s_mic); recover_side(&s_spk);
    assert(!mic_driver.resumes && !spk_driver.resumes);
    reset_pm(true,true);
    notify_bus(true);
    s_spk.epoch++; s_spk.rate=48000;
    publish_locked(&s_spk); // A new caller session invalidates the old recovery.
    notify_bus(false);
    recover_side(&s_spk);
    assert(!spk_driver.resumes && s_spk.rate==48000);
}
static void busy_owner_and_transient_failure_are_retried(void)
{
    reset_pm(false,true); notify_bus(true); notify_bus(false);
    lock_available=false;
    recover_side(&s_spk);
    assert(!spk_driver.suspends && s_status.spk_pm.recover);
    lock_available=true; resume_error=ESP_FAIL;
    recover_side(&s_spk);
    assert(spk_driver.resumes==1 && s_status.spk_pm.recover);
    resume_error=0;
    recover_side(&s_spk);
    assert(spk_driver.resumes==2 && spk_driver.queued && !s_status.spk_pm.recover);
    reset_pm(false,true); notify_bus(true); notify_bus(false);
    suspend_error=ESP_FAIL;
    recover_side(&s_spk); recover_side(&s_spk); recover_side(&s_spk); recover_side(&s_spk);
    assert(spk_driver.suspends==3 && !s_status.spk_pm.recover);
}
int main(void)
{
    bus_resume_rearms_only_owned_streams();
    stopped_gone_and_replaced_sessions_stay_stopped();
    busy_owner_and_transient_failure_are_retried();
    puts("PASS UAC bus lifecycle: deferred exact-format rearm, transient PCM timeout, idle/stop/gone/epoch guards, bounded retry");
    return 0;
}
#endif
