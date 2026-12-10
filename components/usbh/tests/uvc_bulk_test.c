// SPDX-License-Identifier: Apache-2.0
// Exercises the production wrapper and, with BASELINE, the pinned driver.
#include <stdlib.h>
#include "uvc_fixture.h"

void __wrap_bulk_transfer_callback(usb_transfer_t *transfer);
void __real_bulk_transfer_callback(usb_transfer_t *transfer);
void usbh_uvc_bulk_reset(void);
esp_err_t __wrap_uvc_host_stream_control_probe(uvc_host_stream_hdl_t stream,
                                               uvc_host_stream_format_t *format, uvc_vs_ctrl_t *result);

static uint8_t frame_storage[64 * 1024], expected[32 * 1024], wire[40 * 1024];
static uvc_host_frame_t frame;
static bool available;
static size_t wanted, received, callbacks, submits, events, returned;
static uint32_t maximum_payload;

esp_err_t __real_uvc_host_stream_control_probe(uvc_host_stream_hdl_t stream,
                                               uvc_host_stream_format_t *format, uvc_vs_ctrl_t *result)
{
    (void)stream; (void)format;
    result->dwMaxPayloadTransferSize = maximum_payload;
    return ESP_OK;
}
uvc_host_frame_t *uvc_frame_get_empty(uvc_stream_t *stream)
{
    (void)stream;
    if (!available) return NULL;
    available = false;
    frame.data_len = 0;
    return &frame;
}
esp_err_t uvc_host_frame_return(uvc_stream_t *stream, uvc_host_frame_t *f)
{
    (void)stream;
    assert(f == &frame && !available);
    available = true;
    returned++;
    return ESP_OK;
}
esp_err_t uvc_frame_add_data(uvc_host_frame_t *f, const uint8_t *data, size_t size)
{
    if (size > f->data_buffer_len - f->data_len) return ESP_ERR_INVALID_SIZE;
    memcpy(f->data + f->data_len, data, size);
    f->data_len += size;
    return ESP_OK;
}
bool uvc_frame_payload_header_validate(const uvc_payload_header_t *h, size_t size)
{
    if (size < 2 || h->bHeaderLength < 2 || h->bHeaderLength > size || h->bHeaderLength > 12) return false;
    return h->bHeaderLength >= 2 + (h->bmHeaderInfo.presentation_time ? 4 : 0) +
                                (h->bmHeaderInfo.source_clock_reference ? 6 : 0);
}
esp_err_t usb_host_transfer_submit(usb_transfer_t *transfer)
{
    (void)transfer; submits++; return ESP_OK;
}
esp_err_t uvc_host_stream_pause(uvc_stream_t *stream)
{
    stream->dynamic.streaming = false; return ESP_OK;
}
static bool complete(const uvc_host_frame_t *f, void *ctx)
{
    (void)ctx;
    callbacks++;
    received = f->data_len;
    assert(f->data_len == wanted);
    assert(!memcmp(f->data, expected, wanted));
    return true;
}
static void event(const uvc_host_stream_event_data_t *e, void *ctx)
{
    (void)e; (void)ctx; events++;
}
static void init(uvc_stream_t *s, uint32_t max, size_t size)
{
    memset(s, 0, sizeof(*s));
    s->constant.frame_cb = complete;
    s->constant.stream_cb = event;
    s->dynamic.streaming = true;
    s->dynamic.vs_format.format = UVC_VS_FORMAT_MJPEG;
    s->single_thread.current_frame_id = 2;
    frame = (uvc_host_frame_t){.data=frame_storage, .data_buffer_len=sizeof(frame_storage)};
    available = true;
    maximum_payload = max;
    wanted = size;
    received = callbacks = submits = events = returned = 0;
    for (size_t i = 0; i < size; i++) expected[i] = (uint8_t)(i * 73 + 31);
    expected[0] = 0xff; expected[1] = 0xd8;
    expected[size-2] = 0xff; expected[size-1] = 0xd9;
    usbh_uvc_bulk_reset();
    uvc_vs_ctrl_t result;
    assert(__wrap_uvc_host_stream_control_probe(s, &s->dynamic.vs_format, &result) == ESP_OK);
    assert(result.dwMaxPayloadTransferSize == max);
}
static void send(uvc_stream_t *s, uint8_t *data, size_t size, size_t urb)
{
    usb_transfer_t t = {.data_buffer=data, .data_buffer_size=urb, .num_bytes=(int)urb,
                       .actual_num_bytes=(int)size, .status=USB_TRANSFER_STATUS_COMPLETED, .context=s};
#ifdef BASELINE
    __real_bulk_transfer_callback(&t);
#else
    __wrap_bulk_transfer_callback(&t);
#endif
}
static size_t payload(uint8_t *to, unsigned fid, bool eof, size_t offset, size_t count)
{
    to[0] = 2; to[1] = 0x80 | fid | (eof ? 2 : 0);
    memcpy(to+2, expected+offset, count);
    return count+2;
}
static void merged_frame(size_t urb, size_t frame_size, unsigned fid)
{
    uvc_stream_t s;
    init(&s, 2048, frame_size);
    size_t wire_n = 0;
    for (size_t i = 0; i < wanted;) {
        size_t n = wanted-i > 2046 ? 2046 : wanted-i;
        wire_n += payload(wire+wire_n, fid, i+n == wanted, i, n);
        i += n;
    }
    for (size_t i = 0; i < wire_n; i += urb) {
        size_t n = wire_n-i > urb ? urb : wire_n-i;
        send(&s, wire+i, n, urb);
    }
    assert(callbacks == 1 && received == wanted && returned == 1 && available && !events);
}
int main(void)
{
    // Reproduce: five 2048-byte UVC payloads in a 10 KiB host transfer.
    merged_frame(10*1024, 19001, 0);
    // Payload boundaries may sit inside or across URB boundaries.
    for (size_t urb = 512; urb <= 10*1024; urb += 512) {
        merged_frame(urb, 17033, 0);
        merged_frame(urb, 2046*8, 1); // EOF in a full maximum-sized payload.
    }
    uvc_stream_t s;
    init(&s, 2048, 141);
    size_t n = payload(wire, 0, true, 0, wanted);
    send(&s, wire, n, 10*1024); // Single payload carries SOI, data, EOF and EOI.
    assert(callbacks == 1 && returned == 1 && available);
    // Two frames with alternating FID, each ending in its data payload.
    init(&s, 2048, 1000);
    for (unsigned fid=0; fid<2; fid++) {
        n = payload(wire, fid, true, 0, wanted);
        send(&s, wire, n, 2048);
    }
    assert(callbacks == 2 && returned == 2 && available);
    // A header-only EOF preserves the data from the preceding short payload.
    init(&s, 2048, 1000);
    n = payload(wire, 0, false, 0, wanted);
    send(&s, wire, n, 2048);
    wire[0] = 2; wire[1] = 0x82;
    send(&s, wire, 2, 2048);
    assert(callbacks == 1 && returned == 1 && available);
    // A ZLP ends a payload whose last data packet was exactly MPS sized.
    init(&s, 4096, 1022);
    n = payload(wire, 0, true, 0, wanted);
    send(&s, wire, n, 1024);
    assert(!callbacks);
    send(&s, wire, 0, 1024);
    assert(callbacks == 1 && returned == 1 && available);
    // Error and overflow frames are returned, never delivered; next FID recovers.
    init(&s, 2048, 1000);
    n = payload(wire, 0, true, 0, wanted);
    wire[1] |= 0x40;
    send(&s, wire, n, 2048);
    assert(!callbacks && available);
    n = payload(wire, 1, true, 0, wanted);
    send(&s, wire, n, 2048);
    assert(callbacks == 1 && available);
    init(&s, 2048, 1000);
    frame.data_buffer_len = 99;
    n = payload(wire, 0, true, 0, wanted);
    send(&s, wire, n, 2048);
    assert(!callbacks && available && events == 1 && returned == 1);
    frame.data_buffer_len = sizeof(frame_storage);
    n = payload(wire, 1, true, 0, wanted);
    send(&s, wire, n, 2048);
    assert(callbacks == 1 && available);
    // Stopped streams are not restarted by a late USB completion.
    init(&s, 2048, 1000);
    s.dynamic.streaming = false;
    n = payload(wire, 0, true, 0, wanted);
    send(&s, wire, n, 2048);
    assert(!submits && !callbacks);
    puts("PASS UVC bulk: merged/split URBs, EOF data, full/single payloads, FID, ZLP, errors, overflow, stopped stream");
    return 0;
}
