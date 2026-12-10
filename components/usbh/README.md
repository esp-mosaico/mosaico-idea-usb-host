# USB Host component

`usbh` owns one ESP-IDF host controller for the lifetime of the boot. It handles
HID keyboards/mice/gamepads, XInput, MIDI input, UVC MJPEG/YUY2 cameras, UAC1
microphones/speakers and one FAT mass-storage drive. The application owns USB
VBUS/power preparation and its input queues, media processing and file operations.
It does not need the USB Host UI, display, networking or audio engine.

## Reuse in an ESP-IDF project

Copy `components/usbh` and the small `components/app_types` component together.
The latter defines copied device snapshots and normalized input events; it has
no UI or board dependency. In the consuming component:

```cmake
idf_component_register(SRCS "main.c" INCLUDE_DIRS "." PRIV_REQUIRES usbh)
```

The component's `idf_component.yml` pins the USB host/class dependencies; its
CMake applies the UAC cleanup/timing/submit-order and S31 CTD adaptations to local
build copies. Keep `cmake/` and `tools/` with the component. No application-root
patch step or copy of this project's `main/` is needed. The UVC bulk adaptation
uses the pinned driver's private ABI, so changing a dependency version requires
reviewing these adaptations together.

This implementation targets ESP32-S31 with PSRAM, a dual-core scheduler and the
S31 USB HAL. Host/class task stacks use PSRAM on core 1 and cannot write flash or
give stack buffers to DMA. Preserve the relevant settings in the project's
[`sdkconfig.defaults`](../../sdkconfig.defaults): PSRAM/task stack support,
`CONFIG_FREERTOS_HZ=1000`, USB DMA in PSRAM, 4096-byte control transfers and FATFS
filename settings. Enable hub support when using hubs. The S31 cannot split
transactions; a High-Speed root hub triggers a port restart at Full Speed so
its Full/Low-Speed children can work. This is not a drop-in portable controller
driver for other ESP32 targets.

| Public header | Application responsibility |
| --- | --- |
| `usbh_core.h` | Start once, receive copied input, inspect device snapshots |
| `usbh_hid.h` | Request gamepad rumble and keyboard LEDs |
| `usbh_camera.h` | Select one stream and consume/return frames |
| `usbh_audio.h` | Open and stream one microphone and one speaker |
| `usbh_msc.h` | Protect short file operations under `/usb` |

`usbh.h` remains the compatible aggregate include. Function signatures and public
structure layouts are unchanged. `usbh_pcm_diag.h` is optional developer
instrumentation, not part of normal streaming setup.

## Start and receive input

Prepare the board's VBUS/power first, then call `usbh_start()` from one
application task. Installation blocks; enumeration is asynchronous. A successful
start does not imply a device is already available. There is no whole-host stop,
deinit or rollback. Repeated start after installation returns
`ESP_ERR_INVALID_STATE`; if installation partly succeeds and a later stage
fails, preserve callback contexts and reset before retrying. Allocation or host
installation failures before any host is installed can be retried. The component
installs ESP-IDF's host library, which sets up the PHY; the application must not
install another host stack or create a competing PHY instance.

```c
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "usbh_core.h"

static QueueHandle_t input_queue;

static void on_input(const app_input_t *event, void *ctx)
{
    /* Copy the borrowed event; a full application queue drops this event. */
    xQueueSend((QueueHandle_t)ctx, event, 0);
}

esp_err_t example_host_start(void)
{
    if (!input_queue) {
        input_queue = xQueueCreate(16, sizeof(app_input_t));
    }
    if (!input_queue) {
        return ESP_ERR_NO_MEM;
    }
    const usbh_config_t cfg = {.on_input = on_input, .ctx = input_queue};
    return usbh_start(&cfg);
}
```

An application task receives `app_input_t` with `xQueueReceive()`. The callback
can run concurrently in USB class/monitor tasks, including before start returns.
Never block, perform file/flash I/O or issue USB control calls from it. The queue
and context above remain valid until reset. `usbh_snapshot()` updates only USB
fields of a caller-owned `app_snapshot_t`; device addresses can be reused after
disconnect. Rumble and LED requests are asynchronous and can race unplug.

## Camera frames

After `usbh_cam_info()` reports a usable camera, start a stream from an application
task. Open negotiates with the device and can take seconds. This small consumer
does no image processing and releases each frame immediately:

```c
#include <stdatomic.h>
#include "usbh_camera.h"

static atomic_uint received_frames;

static bool on_frame(const usbh_frame_t *frame, void *ctx)
{
    (void)ctx;
    if (frame->data && frame->len) {
        atomic_fetch_add(&received_frames, 1);
    }
    return false; /* No retained frame: the driver reuses its buffer. */
}

esp_err_t example_camera_start(void)
{
    usbh_cam_info_t info;
    usbh_cam_info(&info);
    return info.present ? usbh_cam_start(0, on_frame, NULL) : ESP_ERR_NOT_FOUND;
}
```

For decoding/saving in another task, copy the **descriptor** into a queue without
waiting and return `true` only if that transfer succeeds. The descriptor pointer
itself expires when the callback returns. The worker borrows `data` until it calls
`usbh_cam_frame_return(frame.token)` exactly once. On a full queue return `false`;
the driver releases the frame. Do not free or modify driver data/token.

`usbh_cam_stop()` stops delivery but can return while an in-flight callback or
loan still exists. Keep the context/worker alive, return outstanding loans even
after unplug, and let the component retry closure. A new start is rejected while
the old stream cannot close. See [`components/app_cam/app_cam.c`](../app_cam/app_cam.c) for
the actual worker/mailbox and its stop gate; changing a check-before-enqueue gate
without coordinating stop can leak a late frame. One application owner should
serialize stream selection/start/stop.

## UAC1 audio

Use one application owner for each direction. Open/close/control can block, and
open restarts an existing stream. The requested rate is tried first, followed by
48000/44100/32000/24000/16000/8000 Hz; inspect the returned rate and channel count.
This is a preference order, not nearest-rate resampling. Wire formats wider than
16 bits are converted to/from signed 16-bit interleaved PCM. UAC2 is unsupported.

```c
#include "usbh_audio.h"

/* Keep this format with the speaker owner's state. */
static uint32_t speaker_rate;
static uint8_t speaker_channels;

esp_err_t example_speaker_open(void)
{
    return usbh_spk_open(48000, &speaker_rate, &speaker_channels);
}

esp_err_t example_speaker_block(const int16_t *pcm, size_t frames)
{
    if (!speaker_channels || frames > SIZE_MAX / (sizeof(*pcm) * speaker_channels)) {
        return ESP_ERR_INVALID_ARG;
    }
    return usbh_spk_write(pcm, frames * sizeof(*pcm) * speaker_channels, 20);
}

esp_err_t example_microphone_once(int16_t *pcm, size_t cap, size_t *got)
{
    if (!got) {
        return ESP_ERR_INVALID_ARG;
    }
    *got = 0;
    uint32_t rate;
    uint8_t channels;
    esp_err_t err = usbh_mic_open(48000, &rate, &channels);
    if (err == ESP_OK) {
        /* cap must contain whole frames at the returned channel count. */
        err = usbh_mic_read(pcm, cap, got, 100);
        usbh_mic_close();
    }
    return err;
}
```

Feed speaker blocks continuously at `speaker_rate` and call `usbh_spk_close()`
when playback ends. A successful write copies PCM into a ring buffer; it does
not wait for audible playback. Close stops the stream and can discard queued
audio. A failed write may already have queued a prefix, so do not blindly retry
the entire block. Microphone reads copy into the caller's buffer and can return
fewer bytes; check both the error and `*got`. For continuous capture, open once,
read repeatedly and close when finished.

All byte counts/capacities must be nonzero whole PCM frames. `timeout_ms` covers
ring-buffer waits, separately for each wide-format write chunk; it is not a
deadline for the whole API call or mutex/control waits. I/O can fail on unplug;
close remains safe, and the next open must await a new device. Closing a stream
keeps its class interface installed until unplug. Info getters copy published
state without waiting for stream locks; rates/channels are zero when closed.

## FAT drive file access

One drive mounts automatically at `USBH_DRIVE_PATH`; unreadable filesystems are
reported without formatting. Pair **every** `usbh_drive_begin()` with
`usbh_drive_end()` in the same task, including when begin returns false:

```c
#include <stdio.h>
#include "usbh_msc.h"

size_t example_read_file(void *data, size_t cap)
{
    size_t got = 0;
    if (usbh_drive_begin()) {
        FILE *file = fopen(USBH_DRIVE_PATH "/example.bin", "rb");
        if (file) {
            got = fread(data, 1, cap, file);
            fclose(file);
        }
    }
    usbh_drive_end();
    return got;
}
```

The recursive bracket delays unmount; it cannot prevent unplug or failed I/O.
Keep open/use/close short and in one bracket where possible. Never wait for
another task or USB event while holding it. `usbh_drive_info()` reports mount
state and a generation counter; a snapshot is not a file-operation lock.

The pinned MSC 1.3.0 driver is compiled from a checked generated copy with a
30-second timeout per bulk transfer, including the command status response.
Retained NAND writes can take over 10 seconds during copy-on-write/GC, and a
5-second cancellation loses that still-pending status. Control transfers and
the ready-state retry policy keep their original 5-second values. This is a
bounded transfer wait, not a deadline for an entire file operation; the existing
endpoint halt/flush cancellation cleanup is unchanged. The generator and native
check live under `cmake/msc_bulk_timeout.cmake`, `tools/patch_msc_bulk_timeout.py`
and `tests/msc_timeout_test.py`; managed sources are never edited.

For existing native transport/ownership checks and the corresponding hardware
scenarios, see [`tests/README.md`](tests/README.md). Validate actual camera
stop/unplug with borrowed frames, audio close/reopen and unplug during I/O, input
reconnect, and drive removal during short bracketed operations on the board.
