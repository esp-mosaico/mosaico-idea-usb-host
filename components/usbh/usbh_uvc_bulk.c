// SPDX-License-Identifier: Apache-2.0
// usb_host_uvc 2.6.0 drops data in an EOF payload and only recognizes payload
// boundaries at short packets. UVC bulk also ends a payload at the negotiated
// dwMaxPayloadTransferSize: several full payloads can share one host URB.
// Keep this adaptation in the application, without editing managed components.
#include <string.h>

#include "esp_log.h"
#include "uvc_control.h"
#include "uvc_critical_priv.h"
#include "uvc_frame_priv.h"
#include "uvc_stream.h"
#include "uvc_types_priv.h"

static const char *TAG = "usbh_uvc_bulk";

/* USB Host opens at most one camera stream. Reset only after the old stream has
 * stopped and returned every transfer; all parser updates run on uvc_drv. */
static struct {
    uvc_stream_t *stream;
    uint32_t max_payload, offset;
    bool eof, discard, ended, reset_done;
} bulk;

void usbh_uvc_bulk_reset(void)
{
    memset(&bulk, 0, sizeof(bulk));
}

esp_err_t __real_uvc_host_stream_control_probe(uvc_host_stream_hdl_t stream,
                                               uvc_host_stream_format_t *format, uvc_vs_ctrl_t *result);
void __real_bulk_transfer_callback(usb_transfer_t *transfer);

esp_err_t __wrap_uvc_host_stream_control_probe(uvc_host_stream_hdl_t stream,
                                               uvc_host_stream_format_t *format, uvc_vs_ctrl_t *result)
{
    uvc_vs_ctrl_t negotiated = {0};
    const esp_err_t err = __real_uvc_host_stream_control_probe(stream, format, &negotiated);
    if (result) {
        *result = negotiated;
    }
    if (err == ESP_OK && negotiated.dwMaxPayloadTransferSize >= 2) {
        bulk.stream = stream;
        bulk.max_payload = negotiated.dwMaxPayloadTransferSize;
        bulk.offset = 0;
        bulk.ended = bulk.eof = bulk.discard = bulk.reset_done = false;
        ESP_LOGI(TAG, "negotiated bulk payload: %lu bytes", (unsigned long)bulk.max_payload);
    }
    return err;
}

static void frame_complete(uvc_stream_t *stream)
{
    UVC_ENTER_CRITICAL();
    uvc_host_frame_t *frame = stream->dynamic.current_frame;
    stream->dynamic.current_frame = NULL;
    const bool deliver = stream->dynamic.streaming && stream->constant.frame_cb && frame && frame->data_len &&
                         !stream->single_thread.skip_current_frame;
    UVC_EXIT_CRITICAL();
    if (frame && (!deliver || stream->constant.frame_cb(frame, stream->constant.cb_arg))) {
        uvc_host_frame_return(stream, frame);
    }
}

static void frame_event(uvc_stream_t *stream, enum uvc_host_dev_event type)
{
    if (stream->constant.stream_cb) {
        const uvc_host_stream_event_data_t event = {.type = type};
        stream->constant.stream_cb(&event, stream->constant.cb_arg);
    }
}

static void payload_header(uvc_stream_t *stream, const uint8_t *data, size_t available, size_t *header_size)
{
    const uvc_payload_header_t *header = (const uvc_payload_header_t *)data;
    bulk.discard = !uvc_frame_payload_header_validate(header, available) || data[0] > bulk.max_payload;
    *header_size = 0;
    if (bulk.discard) {
        stream->single_thread.skip_current_frame = true;
        return;
    }
    *header_size = header->bHeaderLength;
    const unsigned fid = header->bmHeaderInfo.frame_id;
    if (fid != stream->single_thread.current_frame_id) {
        /* FID can terminate the previous frame when a camera omits EOF. */
        frame_complete(stream);
        stream->single_thread.current_frame_id = fid;
        stream->single_thread.skip_current_frame = false;
        bulk.ended = false;
    }
    bulk.eof = header->bmHeaderInfo.end_of_frame;
    stream->single_thread.skip_current_frame |= header->bmHeaderInfo.error || bulk.ended;
    if (!stream->single_thread.skip_current_frame && UVC_ATOMIC_LOAD(stream->dynamic.streaming)) {
        UVC_ENTER_CRITICAL();
        bool need = stream->dynamic.streaming && !stream->dynamic.current_frame;
        UVC_EXIT_CRITICAL();
        if (need) {
            uvc_host_frame_t *empty = uvc_frame_get_empty(stream);
            if (!empty) {
                stream->single_thread.skip_current_frame = true;
                frame_event(stream, UVC_HOST_FRAME_BUFFER_UNDERFLOW);
            } else {
                UVC_ENTER_CRITICAL();
                if (stream->dynamic.streaming && !stream->dynamic.current_frame) {
                    stream->dynamic.current_frame = empty;
                    empty = NULL;
                }
                UVC_EXIT_CRITICAL();
                if (empty) {
                    uvc_host_frame_return(stream, empty);
                    stream->single_thread.skip_current_frame = true;
                }
            }
        }
    }
}

static void frame_data(uvc_stream_t *stream, const uint8_t *data, size_t size)
{
    if (!size || bulk.discard || stream->single_thread.skip_current_frame) {
        return;
    }
    UVC_ENTER_CRITICAL();
    bool streaming = stream->dynamic.streaming;
    uvc_host_frame_t *frame = streaming ? stream->dynamic.current_frame : NULL;
    if (frame) {
        stream->dynamic.current_frame = NULL;
    }
    UVC_EXIT_CRITICAL();
    if (!streaming) {
        stream->single_thread.skip_current_frame = true;
        return;
    }
    if (!frame) {
        stream->single_thread.skip_current_frame = true;
        frame_event(stream, UVC_HOST_FRAME_BUFFER_OVERFLOW);
        return;
    }
    if (uvc_frame_add_data(frame, data, size) != ESP_OK) {
        stream->single_thread.skip_current_frame = true;
        frame_event(stream, UVC_HOST_FRAME_BUFFER_OVERFLOW);
    } else if (stream->dynamic.vs_format.format == UVC_VS_FORMAT_MJPEG && frame->data_len >= 2 &&
               (frame->data[0] != JPEG_MARKER || frame->data[1] != JPEG_SOI)) {
        stream->single_thread.skip_current_frame = true;
    }
    UVC_ENTER_CRITICAL();
    if (stream->dynamic.streaming && !stream->dynamic.current_frame) {
        stream->dynamic.current_frame = frame;
        frame = NULL;
    }
    UVC_EXIT_CRITICAL();
    if (frame) {
        uvc_host_frame_return(stream, frame);
        stream->single_thread.skip_current_frame = true;
    }
}

static void payload_complete(uvc_stream_t *stream)
{
    if (bulk.eof && !bulk.discard) {
        frame_complete(stream);
        bulk.ended = true;
    }
    bulk.offset = 0;
    bulk.eof = bulk.discard = false;
}

void __wrap_bulk_transfer_callback(usb_transfer_t *transfer)
{
    uvc_stream_t *stream = transfer->context;
    if (stream != bulk.stream || !bulk.max_payload || transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        __real_bulk_transfer_callback(transfer);
        return;
    }
    if (!UVC_ATOMIC_LOAD(stream->dynamic.streaming)) {
        return;
    }
    if (stream->single_thread.current_frame_id == 2) {
        /* The class resets FID on every start/resume. Reset parser state once per
         * start/resume so an invalid header on URB 1 cannot wipe URB 2 mid-payload. */
        if (!bulk.reset_done) {
            bulk.offset = 0;
            bulk.eof = bulk.discard = bulk.ended = false;
            bulk.reset_done = true;
        }
    } else {
        bulk.reset_done = false;
    }
    const uint8_t *data = transfer->data_buffer;
    size_t left = transfer->actual_num_bytes;
    while (left) {
        if (!bulk.offset) {
            size_t header_size;
            payload_header(stream, data, left, &header_size);
            bulk.offset = (uint32_t)header_size;
            data += header_size;
            left -= header_size;
        }
        size_t size = bulk.max_payload - bulk.offset;
        if (size > left) {
            size = left;
        }
        frame_data(stream, data, size);
        bulk.offset += (uint32_t)size;
        data += size;
        left -= size;
        if (bulk.offset == bulk.max_payload) {
            payload_complete(stream);
        }
    }
    /* Short packets (including ZLP) terminate an underfilled payload. Full
     * payloads above are already closed at the negotiated maximum. */
    if ((size_t)transfer->actual_num_bytes < (size_t)transfer->num_bytes && bulk.offset) {
        payload_complete(stream);
    }
    if (UVC_ATOMIC_LOAD(stream->dynamic.streaming)) {
        const esp_err_t err = usb_host_transfer_submit(transfer);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "bulk resubmit failed: %d", (int)err);
            (void)uvc_host_stream_pause(stream);
        }
    }
}
