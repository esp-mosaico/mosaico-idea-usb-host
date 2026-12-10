# Audio files

This component handles files, independently of USB and the USB Host UI. USB UAC
continues to carry PCM; encoding and container parsing run in the application
I/O worker, outside audio callbacks and the real-time mixer.

| File | Supported behavior |
| --- | --- |
| `.opus` recording | Standard Ogg Opus, 16 kHz mono input, 24 kbps, 20 ms frames |
| `.opus` / `.ogg` playback | Ogg Opus mapping family 0, mono/stereo, 48 kHz PCM output |
| `.mp3` playback | Official MP3 decoder, mono/stereo PCM16 output |
| `.wav` playback | PCM16, mono/stereo, 8–96 kHz; legacy streaming headers are bounded by the actual file |

Dependencies are pinned to Espressif `esp_audio_codec` 2.5.0 and `media_lib_sal`
1.0.2. The encoder uses the standard libopus API exported by that pinned S31
archive. Ogg framing, CRC, pre-skip, final padding and EOS are handled locally;
no SDK source or private codec-handle layout is modified.

## Call from one I/O owner

Add `PRIV_REQUIRES app_audio_codec`, then include `app_audio_codec.h`.
Every handle and its borrowed `FILE *` has one owner. Component close functions
release codec state and never close the file. Use a sufficiently large worker
stack: USB Host uses 48 KiB in PSRAM and checks its actual high-water mark on hardware.

```c
#include "app_audio_codec.h"

esp_err_t save_voice(const char *path, const int16_t *pcm, size_t samples)
{
    FILE *file = fopen(path, "wb");
    if (!file) return ESP_FAIL;
    app_audio_encoder_t *encoder = NULL;
    esp_err_t err = app_audio_encoder_open(file, &encoder);
    if (err == ESP_OK) err = app_audio_encoder_write(encoder, pcm, samples);
    if (encoder) {
        esp_err_t finish = app_audio_encoder_close(encoder);
        if (err == ESP_OK) err = finish;
    }
    if (fclose(file) != 0 && err == ESP_OK) err = ESP_FAIL;
    return err;
}
```

For playback, `decoder_open()` obtains the PCM format and retains the first
decoded frame. Repeatedly call `decoder_read()` with a whole-frame byte capacity;
`ESP_OK` with zero bytes means EOF. Close the decoder before closing its file.
Changing sample rate/channel count midstream is rejected. Ogg playback supports
one logical stream and packets up to 16 KiB. `file_info()` preserves the file
position; zero duration means unknown, including MP3 without a duration index.

## Use in USB Host

The existing recorder creates `.opus` files. The media index keeps actual file
names, so old WAV and imported MP3 recordings remain available. The existing
copy-to-USB action copies compressed files unchanged and fixes sizes only in
legacy streaming-WAV exports.

Import through an already running Gateway on the UART control link:

```sh
python3 tools/usb_host_live.py DEVICE_ID ENDPOINT --import-audio file.mp3 --gateway http://127.0.0.1:63480
```

The import uses bounded chunks, CRC32, a new recording name and atomic staging;
it never overwrites an existing recording. A timed-out write is reconciled by
status queries. Stop, abort or a 30-second inactive transfer removes only its
own unpublished staging file. Playback uses the existing recorder list or
`tools/usb_host_live.py DEVICE_ID ENDPOINT --test 'play R0024.mp3'`.
