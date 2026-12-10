// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_LOGD(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)
#define UVC_ENTER_CRITICAL() ((void)0)
#define UVC_EXIT_CRITICAL() ((void)0)
#define UVC_ATOMIC_LOAD(x) (x)
#define JPEG_MARKER 0xff
#define JPEG_SOI 0xd8
#define UVC_VS_FORMAT_MJPEG 7
#define UVC_STREAM_BULK_PACKET_SOF 0
#define UVC_STREAM_BULK_PACKET_DATA 1
#define UVC_STREAM_BULK_PACKET_EOF 2
#define USB_TRANSFER_STATUS_COMPLETED 0
#define USB_TRANSFER_STATUS_NO_DEVICE 1
#define USB_TRANSFER_STATUS_CANCELED 2
#define USB_TRANSFER_STATUS_ERROR 3
#define USB_TRANSFER_STATUS_OVERFLOW 4
#define USB_TRANSFER_STATUS_STALL 5
#define USB_TRANSFER_STATUS_TIMED_OUT 6
#define USB_TRANSFER_STATUS_SKIPPED 7
typedef struct {
    uint8_t bHeaderLength;
    union {
        uint8_t val;
        struct {
            uint8_t frame_id:1, end_of_frame:1, presentation_time:1, source_clock_reference:1;
            uint8_t reserved:1, still_image:1, error:1, end_of_header:1;
        };
    } bmHeaderInfo;
} uvc_payload_header_t;
typedef struct { int h_res, v_res, format; float fps; } uvc_host_stream_format_t;
typedef struct { uint32_t dwMaxPayloadTransferSize; } uvc_vs_ctrl_t;
typedef struct { uint8_t *data; size_t data_len, data_buffer_len; uvc_host_stream_format_t vs_format; } uvc_host_frame_t;
enum uvc_host_dev_event {
    UVC_HOST_FRAME_BUFFER_OVERFLOW, UVC_HOST_FRAME_BUFFER_UNDERFLOW,
    UVC_HOST_DEVICE_DISCONNECTED, UVC_HOST_TRANSFER_ERROR,
    UVC_HOST_DEVICE_SUSPENDED, UVC_HOST_DEVICE_RESUMED
};
typedef struct {
    enum uvc_host_dev_event type;
    struct { void *stream_hdl; } device_disconnected;
    struct { void *stream_hdl; } device_suspended_resumed;
    struct { esp_err_t error; } transfer_error;
} uvc_host_stream_event_data_t;
typedef bool (*uvc_host_frame_callback_t)(const uvc_host_frame_t *, void *);
typedef void (*uvc_host_stream_callback_t)(const uvc_host_stream_event_data_t *, void *);
typedef struct uvc_host_stream_s {
    struct { uvc_host_frame_callback_t frame_cb; uvc_host_stream_callback_t stream_cb; void *cb_arg; } constant;
    struct { bool streaming; uvc_host_frame_t *current_frame; uvc_host_stream_format_t vs_format; } dynamic;
    struct { int next_bulk_packet; bool skip_current_frame; uint8_t current_frame_id; } single_thread;
} uvc_stream_t;
typedef uvc_stream_t *uvc_host_stream_hdl_t;
typedef struct { uint8_t *data_buffer; size_t data_buffer_size; int num_bytes, actual_num_bytes, status; void *context; } usb_transfer_t;
uvc_host_frame_t *uvc_frame_get_empty(uvc_stream_t *stream);
esp_err_t uvc_host_frame_return(uvc_stream_t *stream, uvc_host_frame_t *frame);
esp_err_t uvc_frame_add_data(uvc_host_frame_t *frame, const uint8_t *data, size_t size);
bool uvc_frame_payload_header_validate(const uvc_payload_header_t *header, size_t size);
esp_err_t usb_host_transfer_submit(usb_transfer_t *transfer);
esp_err_t uvc_host_stream_pause(uvc_stream_t *stream);
static inline void uvc_frame_reset(uvc_host_frame_t *frame) { frame->data_len = 0; }
