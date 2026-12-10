#!/usr/bin/env python3
"""Generate checked UAC 1.5.0 HS packet timing, queue duration and diagnostics."""
import argparse
import hashlib
import pathlib

# UAC 1.5.0 plus this project's checked patch_uac_cleanup.py output. Changes to
# either input must be reviewed; never silently apply a context-only patch.
EXPECTED_SHA256 = '952cfa957b42de4c5039cc9a3d93d61f2a3a246d9b4084492ff0f6280f34e57c'
# Queue sizing uses the pinned host controller's 64 qTDs and three-slot margin.
EXPECTED_HCD_SHA256 = 'f7be5cff2be70176baab93e1b4e643e1d5bd3cd56383f01cc79392c76c5adc15'

OLD_FIELDS = '''    uint32_t packet_size_frac;                 /*!< remainder in frames/second when dividing sample_rate by 1000, i.e. sample_rate % 1000 */
    uint32_t packet_frac_accum;                /*!< running fractional frame accumulator (0..999) */'''
NEW_FIELDS = '''    uint32_t packet_size_frac;                 /*!< fractional audio frames per endpoint service interval */
    uint32_t packet_frac_accum;                /*!< running fractional audio-frame accumulator */
    uint32_t packet_time_base;                 /*!< USB frames/s (FS) or microframes/s (HS) */
    uac_stream_stats_t stream_stats;            /*!< protected by the UAC critical section */
    uint32_t pcm_epoch;                        /*!< independent of resettable log bins */'''

STATS_TYPE = '''/* Diagnostics count packet outcomes, rather than treating an overall
 * COMPLETED URB as proof that all isochronous packets reached the device. */
typedef struct {
    TickType_t epoch, last_completion;
    bool completion_valid;
    uint32_t urbs, packets, bytes, skipped, errors, empty, submit_failed, max_gap_ms;
    uint32_t pcm_samples, pcm_peak, pcm_step, pcm_jumps;
    int16_t pcm_prev, pcm_prev2;
} uac_stream_stats_t;

'''

OLD_SETUP = '''    iface->packet_frame_size = frame_size;
    iface->packet_size = (sample_rate / 1000) * frame_size;
    iface->packet_size_frac = sample_rate % 1000;
    iface->packet_frac_accum = 0;
    if (iface->packet_size_frac) {
        ESP_LOGD(TAG, "packet_size %" PRIu32 " / %" PRIu32 " bytes (frame_size=%" PRIu32 "), using fractional accumulator",
                 iface->packet_size, iface->packet_size + frame_size, frame_size);
    }
    UAC_GOTO_ON_FALSE((iface->packet_size + (iface->packet_size_frac ? frame_size : 0)) <= iface->iface_alt[iface->cur_alt].ep_mps,
                      ESP_ERR_INVALID_SIZE, "Calculated packet size exceeds endpoint max packet size");'''
NEW_SETUP = '''    UAC_GOTO_ON_ERROR(_uac_prepare_packet_timing(iface, sample_rate, frame_size),
                      "Unable to configure endpoint service-interval pacing");'''

TX_SUBMIT = '''/* Caller holds the TX transaction mutex. Publish reusable ownership
 * before releasing it, so a writer cannot miss a newly available transfer. */
static void _uac_tx_return_free(uac_iface_t *iface, usb_transfer_t *transfer)
{
    UAC_ENTER_CRITICAL();
    for (int i = 0; i < iface->xfer_num; i++) {
        if (iface->xfer_list[i] == transfer) {
            iface->free_xfer_list[i] = transfer;
            iface->xfer_list[i] = NULL;
            break;
        }
    }
    UAC_EXIT_CRITICAL();
}

static void stream_tx_xfer_submit(usb_transfer_t *out_xfer)
{
    uac_iface_t *iface = out_xfer->context;
    assert(iface);

    /* Both the application writer and the client completion callback enter
     * here. Serialize PCM consumption, packet phase, tracing and SDK enqueue
     * as one transaction. The SDK queues callbacks for its client event loop;
     * it does not invoke a transfer callback synchronously from submit. */
    xSemaphoreTake(iface->ringbuf_mutex, portMAX_DELAY);
    if (iface->state != UAC_INTERFACE_STATE_ACTIVE) {
        _uac_tx_return_free(iface, out_xfer);
        xSemaphoreGive(iface->ringbuf_mutex);
        return;
    }
    uint32_t saved_accum = iface->packet_frac_accum;
    uint32_t urb_size = _uac_fill_tx_xfer_packets(iface, out_xfer);
    size_t data_len = _ring_buffer_get_len(iface->ringbuf);
    if (data_len >= urb_size) {
        size_t actual_num_bytes = 0;
        _ring_buffer_pop(iface->ringbuf, out_xfer->data_buffer, urb_size, &actual_num_bytes, 0);

        const esp_err_t ret = _uac_submit_stream_transfer(out_xfer);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_FINISHED) {
            /* A rejected enqueue produces no completion callback. Return its
             * owner once, without replaying already consumed PCM. The SDK's
             * NOT_FINISHED result instead denotes a pre-existing in-flight
             * URB: never publish that buffer as reusable. */
            _uac_tx_return_free(iface, out_xfer);
        }
        xSemaphoreGive(iface->ringbuf_mutex);
        if (unlikely(actual_num_bytes != urb_size)) {
            ESP_LOGW(TAG, "TX Ringbuffer pop %zu bytes, but requested %" PRIu32 " bytes", actual_num_bytes, urb_size);
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "EP 0x%02x submit failed: %s", out_xfer->bEndpointAddress, esp_err_to_name(ret));
            uac_host_user_interface_callback(iface, UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR);
            return;
        }
        data_len = _ring_buffer_get_len(iface->ringbuf);
        if (data_len <= iface->ringbuf_threshold) {
            uac_host_user_interface_callback(iface, UAC_HOST_DEVICE_EVENT_TX_DONE);
        }
    } else {
        iface->packet_frac_accum = saved_accum;
        _uac_tx_return_free(iface, out_xfer);
        xSemaphoreGive(iface->ringbuf_mutex);
        uac_host_user_interface_callback(iface, UAC_HOST_DEVICE_EVENT_TX_DONE);
    }
}

'''

HELPER = '''/* Endpoint service intervals are 1 ms at Full Speed and
 * 2^(bInterval-1) microframes at High Speed. Use the same rational period for
 * start-time capacity checks and every subsequent TX packet, in both directions. */
static esp_err_t _uac_prepare_packet_timing(uac_iface_t *iface, uint32_t sample_rate, uint32_t frame_size)
{
    UAC_RETURN_ON_FALSE(sample_rate && frame_size, ESP_ERR_INVALID_ARG, "Invalid audio frame size or rate");
    usb_device_info_t information;
    UAC_RETURN_ON_ERROR(usb_host_device_info(iface->parent->dev_hdl, &information), "Unable to get USB speed");
    uint32_t time_base, service_ticks;
    if (information.speed == USB_SPEED_HIGH) {
        uint8_t interval = iface->iface_alt[iface->cur_alt].interval;
        UAC_RETURN_ON_FALSE(interval >= 1 && interval <= 16, ESP_ERR_INVALID_ARG, "Invalid HS bInterval");
        time_base = 8000;
        service_ticks = 1U << (interval - 1);
    } else {
        UAC_RETURN_ON_FALSE(information.speed == USB_SPEED_FULL, ESP_ERR_NOT_SUPPORTED, "Unsupported USB speed");
        /* Preserve this driver's Full-Speed 1 ms policy; descriptor parsing
         * already normalizes Full-Speed isochronous bInterval to one. */
        time_base = 1000;
        service_ticks = 1;
    }
    uint64_t frame_numerator = (uint64_t)sample_rate * service_ticks;
    uint64_t whole_frames = frame_numerator / time_base;
    uint32_t fractional_frames = (uint32_t)(frame_numerator % time_base);
    uint64_t largest_frames = whole_frames + (fractional_frames != 0);
    /* Divide before multiplying: malformed formats cannot overflow the MPS
     * check or narrow a huge packet size into a seemingly valid uint32_t. */
    UAC_RETURN_ON_FALSE(largest_frames <= iface->iface_alt[iface->cur_alt].ep_mps / frame_size,
                        ESP_ERR_INVALID_SIZE, "Calculated packet size exceeds endpoint max packet size");

    /* The dependency's three packets represented 3 ms at FS. At HS bInterval
     * one, that same packet count is only 375 us and exhausts all three URBs
     * in 1.125 ms. Preserve the configured FS queue duration in either speed.
     * The pinned USB 1.6.0 DWC HCD has 64 ISOC qTD slots, with three reserved
     * for its scheduling margin; num_packets * service_ticks must fit 61.
     * Never increase the configured count of URBs or a Full-Speed allocation. */
    UAC_RETURN_ON_FALSE(CONFIG_UAC_NUM_ISOC_URBS >= 1 && CONFIG_UAC_NUM_ISOC_URBS <= UINT8_MAX &&
                        CONFIG_UAC_NUM_PACKETS_PER_URB >= 1 && CONFIG_UAC_NUM_PACKETS_PER_URB <= UINT8_MAX,
                        ESP_ERR_INVALID_ARG, "Invalid isochronous queue configuration");
    uint64_t target_ticks = (uint64_t)CONFIG_UAC_NUM_PACKETS_PER_URB * time_base / 1000;
    uint32_t packets = (uint32_t)((target_ticks + service_ticks - 1) / service_ticks);
    uint32_t maximum_packets = 61U / service_ticks;
    UAC_RETURN_ON_FALSE(maximum_packets, ESP_ERR_NOT_SUPPORTED, "Interval exceeds HCD ISOC descriptor capacity");
    if (packets > maximum_packets) {
        packets = maximum_packets;
    }
    iface->packet_num = (uint8_t)packets;
    iface->packet_frame_size = frame_size;
    iface->packet_size = (uint32_t)whole_frames * frame_size;
    iface->packet_size_frac = fractional_frames;
    iface->packet_frac_accum = 0;
    iface->packet_time_base = time_base;
    memset(&iface->stream_stats, 0, sizeof(iface->stream_stats));
    ESP_LOGI(TAG, "EP 0x%02x queue: %u URBs x %u packets, %" PRIu32 " us/URB",
             iface->iface_alt[iface->cur_alt].ep_addr, iface->xfer_num, iface->packet_num,
             (uint32_t)((uint64_t)iface->packet_num * service_ticks * 1000000 / time_base));
    return ESP_OK;
}

'''

TRACE = '''/* These counters also make silent ISOC SKIPPED packets and failed
 * re-submissions visible during the real-board soak. No per-packet logging. */
static void _uac_trace_stream_transfer(usb_transfer_t *transfer)
{
    uac_iface_t *iface = transfer->context;
    if (iface->state != UAC_INTERFACE_STATE_ACTIVE) {
        return;
    }
    uint32_t packets = 0, bytes = 0, skipped = 0, errors = 0, empty = 0;
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        packets = transfer->num_isoc_packets;
        for (int i = 0; i < transfer->num_isoc_packets; i++) {
            const usb_isoc_packet_desc_t *packet = &transfer->isoc_packet_desc[i];
            if (packet->status == USB_TRANSFER_STATUS_SKIPPED) {
                skipped++;
            } else if (packet->status != USB_TRANSFER_STATUS_COMPLETED) {
                errors++;
            } else if (packet->actual_num_bytes == 0) {
                empty++;
            } else {
                bytes += packet->actual_num_bytes;
            }
        }
    } else {
        errors++;
    }
    TickType_t now = xTaskGetTickCount();
    uac_stream_stats_t snapshot;
    bool log = false;
    UAC_ENTER_CRITICAL();
    uac_stream_stats_t *stats = &iface->stream_stats;
    if (stats->urbs == 0) {
        stats->epoch = now;
    }
    if (stats->completion_valid) {
        uint32_t gap = (uint32_t)(now - stats->last_completion) * portTICK_PERIOD_MS;
        if (gap > stats->max_gap_ms) {
            stats->max_gap_ms = gap;
        }
    }
    stats->last_completion = now;
    stats->completion_valid = true;
    stats->urbs++;
    stats->packets += packets;
    stats->bytes += bytes;
    stats->skipped += skipped;
    stats->errors += errors;
    stats->empty += empty;
    uint32_t elapsed_ms = (uint32_t)(now - stats->epoch) * portTICK_PERIOD_MS;
    if (elapsed_ms >= 5000) {
        snapshot = *stats;
        memset(stats, 0, sizeof(*stats));
        /* A log boundary is not a stream boundary. Preserve both samples so
         * a missing/repeated sample between bins remains observable. */
        stats->pcm_prev = snapshot.pcm_prev;
        stats->pcm_prev2 = snapshot.pcm_prev2;
        /* Bin rotation must not hide the next callback gap. A separate valid
         * bit also preserves a legitimate completion timestamp of zero. */
        stats->last_completion = snapshot.last_completion;
        stats->completion_valid = snapshot.completion_valid;
        log = true;
    }
    UAC_EXIT_CRITICAL();
    if (log) {
        ESP_LOGI(TAG, "EP 0x%02x %" PRIu32 " ms: %" PRIu32 " URBs, %" PRIu32
                 " packets, %" PRIu32 " bytes, skipped %" PRIu32 ", errors %" PRIu32
                 ", zero %" PRIu32 ", submit_failed %" PRIu32 ", max_gap %" PRIu32 " ms; "
                 "PCM left %" PRIu32 " samples, peak %" PRIu32 ", step %" PRIu32 ", jumps %" PRIu32,
                 transfer->bEndpointAddress, elapsed_ms, snapshot.urbs, snapshot.packets, snapshot.bytes,
                 snapshot.skipped, snapshot.errors, snapshot.empty, snapshot.submit_failed, snapshot.max_gap_ms,
                 snapshot.pcm_samples, snapshot.pcm_peak, snapshot.pcm_step, snapshot.pcm_jumps);
    }
}

/* Inspect the actual OUT URB immediately before submission, not the producer's
 * source buffer or a previous completion's actual_num_bytes. Match the device
 * speaker diagnostic: signed PCM16, first channel only, |v-2*prev+prev2| > 300.
 * Other formats and IN transfers deliberately have zero PCM diagnostic samples.
 * These are offered bytes; submit/ISOC failures invalidate a success claim,
 * and even successful completion is not receiver or wire-order proof.
 * No allocation, floating point or per-packet logging. */
static void _uac_trace_tx_pcm(usb_transfer_t *transfer)
{
    uac_iface_t *iface = transfer->context;
    if ((transfer->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) ||
        iface->state != UAC_INTERFACE_STATE_ACTIVE || transfer->num_bytes <= 0 ||
        transfer->num_bytes > transfer->data_buffer_size) {
        return;
    }
    const uac_host_dev_alt_param_t *format = &iface->iface_alt[iface->cur_alt].dev_alt_param;
    if (format->format != UAC_TYPE_I_PCM || format->bit_resolution != 16 || format->subframe_size != 2 ||
        (format->channels != 1 && format->channels != 2)) {
        return;
    }
    uint32_t stride = (uint32_t)format->channels * 2;
    uint32_t samples = (uint32_t)transfer->num_bytes / stride;
    const uint8_t *pcm = transfer->data_buffer;
    UAC_ENTER_CRITICAL();
    uac_stream_stats_t *stats = &iface->stream_stats;
    int32_t prev = stats->pcm_prev, prev2 = stats->pcm_prev2;
    for (uint32_t i = 0; i < samples; i++, pcm += stride) {
        int32_t value = (int16_t)((uint16_t)pcm[0] | (uint16_t)pcm[1] << 8);
        uint32_t peak = (uint32_t)(value < 0 ? -value : value);
        int32_t difference = value - prev;
        uint32_t step = (uint32_t)(difference < 0 ? -difference : difference);
        int32_t bend = value - 2 * prev + prev2;
        if (peak > stats->pcm_peak) {
            stats->pcm_peak = peak;
        }
        if (step > stats->pcm_step) {
            stats->pcm_step = step;
        }
        stats->pcm_jumps += bend > 300 || bend < -300;
        prev2 = prev;
        prev = value;
    }
    stats->pcm_samples += samples;
    stats->pcm_prev = (int16_t)prev;
    stats->pcm_prev2 = (int16_t)prev2;
    UAC_EXIT_CRITICAL();
}

static usbh_txpcm_token_t _uac_capture_before_submit(usb_transfer_t *transfer)
{
    uac_iface_t *iface = transfer->context;
    if ((transfer->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) ||
        iface->state != UAC_INTERFACE_STATE_ACTIVE) {
        return (usbh_txpcm_token_t){0};
    }
    const uac_host_dev_alt_param_t *format = &iface->iface_alt[iface->cur_alt].dev_alt_param;
    return usbh_txpcm_before_submit(iface, iface->pcm_epoch, transfer,
        iface->iface_alt[iface->cur_alt].cur_sampling_freq, format->format, format->bit_resolution,
        format->channels, format->subframe_size, iface->parent->addr, iface->dev_info.iface_num);
}

static void _uac_capture_end(uac_iface_t *iface)
{
    if (iface->dev_info.type == UAC_STREAM_TX) {
        usbh_txpcm_stream_end(iface, iface->pcm_epoch);
    }
}

static esp_err_t _uac_submit_stream_transfer(usb_transfer_t *transfer)
{
    _uac_trace_tx_pcm(transfer);
    usbh_txpcm_token_t token = _uac_capture_before_submit(transfer);
    esp_err_t ret = usb_host_transfer_submit(transfer);
    usbh_txpcm_submit_result(token, ret);
    if (ret != ESP_OK) {
        uac_iface_t *iface = transfer->context;
        UAC_ENTER_CRITICAL();
        iface->stream_stats.submit_failed++;
        UAC_EXIT_CRITICAL();
        /* OUT is reported by its caller after the TX transaction unlocks. */
        if (transfer->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) {
            ESP_LOGE(TAG, "EP 0x%02x submit failed: %s", transfer->bEndpointAddress, esp_err_to_name(ret));
        }
    }
    return ret;
}

'''

def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError('Pinned UAC HS patch context changed; review the local correction')
    return source.replace(old, new, 1)

def check_hcd(source):
    if hashlib.sha256(source.encode()).hexdigest() != EXPECTED_HCD_SHA256:
        raise ValueError('USB HCD source changed; review the UAC isochronous queue capacity before building')

def patch(source):
    if hashlib.sha256(source.encode()).hexdigest() != EXPECTED_SHA256:
        raise ValueError('UAC cleanup output changed; review the High-Speed pacing patch before building')
    source = replace_once(source, OLD_FIELDS, NEW_FIELDS)
    source = replace_once(source, 'typedef struct uac_interface {', STATS_TYPE + 'typedef struct uac_interface {')
    source = replace_once(source, OLD_SETUP, NEW_SETUP)
    source = replace_once(source, 'if (iface->packet_frac_accum >= 1000)',
                          'if (iface->packet_frac_accum >= iface->packet_time_base)')
    source = replace_once(source, 'iface->packet_frac_accum -= 1000;',
                          'iface->packet_frac_accum -= iface->packet_time_base;')
    source = replace_once(source, 'static void stream_rx_xfer_done(', TRACE + 'static void stream_rx_xfer_done(')
    source = replace_once(source, '    switch (in_xfer->status) {',
                          '    _uac_trace_stream_transfer(in_xfer);\n\n    switch (in_xfer->status) {')
    source = replace_once(source, '    switch (out_xfer->status) {',
                          '    _uac_trace_stream_transfer(out_xfer);\n\n    switch (out_xfer->status) {')
    source = replace_once(source, 'usb_host_transfer_submit(in_xfer);', '_uac_submit_stream_transfer(in_xfer);')
    tx_start = source.index('static void stream_tx_xfer_submit(')
    tx_end = source.index('/**\n * @brief UAC OUT Transfer complete callback', tx_start)
    source = replace_once(source, source[tx_start:tx_end], TX_SUBMIT)
    source = replace_once(source,
                          '    UAC_RETURN_ON_ERROR(usb_host_endpoint_halt(iface->parent->dev_hdl, ep_addr), "Unable to HALT EP");\n'
                          '    UAC_RETURN_ON_ERROR(usb_host_endpoint_flush(iface->parent->dev_hdl, ep_addr), "Unable to FLUSH EP");\n'
                          '    usb_host_endpoint_clear(iface->parent->dev_hdl, ep_addr);\n'
                          '    _ring_buffer_flush(iface->ringbuf);',
                          '    esp_err_t halt_err = usb_host_endpoint_halt(iface->parent->dev_hdl, ep_addr);\n'
                          '    esp_err_t flush_err = halt_err == ESP_OK ? usb_host_endpoint_flush(iface->parent->dev_hdl, ep_addr) : halt_err;\n'
                          '    if (flush_err == ESP_OK) {\n'
                          '        usb_host_endpoint_clear(iface->parent->dev_hdl, ep_addr);\n'
                          '    }\n'
                          '    xSemaphoreTake(iface->ringbuf_mutex, portMAX_DELAY);\n'
                          '    _ring_buffer_flush(iface->ringbuf);\n'
                          '    xSemaphoreGive(iface->ringbuf_mutex);\n'
                          '    if (flush_err != ESP_OK) {\n'
                          '        UAC_ENTER_CRITICAL();\n'
                          '        for (int i = 0; i < iface->xfer_num; i++) {\n'
                          '            if (iface->xfer_list[i]) {\n'
                          '                iface->free_xfer_list[i] = iface->xfer_list[i];\n'
                          '                iface->xfer_list[i] = NULL;\n'
                          '            }\n'
                          '        }\n'
                          '        UAC_EXIT_CRITICAL();\n'
                          '        iface->state = UAC_INTERFACE_STATE_READY;\n'
                          '        return flush_err;\n'
                          '    }')
    source = replace_once(source,
                          '            iface->xfer_list[i] = iface->free_xfer_list[i];\n'
                          '            iface->free_xfer_list[i] = NULL;\n'
                          '            UAC_RETURN_ON_ERROR(usb_host_transfer_submit(iface->xfer_list[i]), "Unable to submit RX transfer");',
                          '            iface->xfer_list[i] = iface->free_xfer_list[i];\n'
                          '            iface->free_xfer_list[i] = NULL;\n'
                          '            esp_err_t sub_err = _uac_submit_stream_transfer(iface->xfer_list[i]);\n'
                          '            if (sub_err != ESP_OK) {\n'
                          '                if (sub_err != ESP_ERR_NOT_FINISHED) {\n'
                          '                    iface->free_xfer_list[i] = iface->xfer_list[i];\n'
                          '                    iface->xfer_list[i] = NULL;\n'
                          '                }\n'
                          '                if (i > 0) {\n'
                          '                    uint8_t rx_ep = iface->iface_alt[iface->cur_alt].ep_addr;\n'
                          '                    if (usb_host_endpoint_halt(iface->parent->dev_hdl, rx_ep) == ESP_OK &&\n'
                          '                            usb_host_endpoint_flush(iface->parent->dev_hdl, rx_ep) == ESP_OK) {\n'
                          '                        usb_host_endpoint_clear(iface->parent->dev_hdl, rx_ep);\n'
                          '                    }\n'
                          '                    UAC_ENTER_CRITICAL();\n'
                          '                    for (int r = 0; r < i; r++) {\n'
                          '                        if (iface->xfer_list[r]) {\n'
                          '                            iface->free_xfer_list[r] = iface->xfer_list[r];\n'
                          '                            iface->xfer_list[r] = NULL;\n'
                          '                        }\n'
                          '                    }\n'
                          '                    UAC_EXIT_CRITICAL();\n'
                          '                }\n'
                          '                return sub_err;\n'
                          '            }')
    source = replace_once(source, '    // for RX, we just submit all the transfers',
                          '    /* Start/resume begins a new PCM history and diagnostic bin. */\n'
                          '    UAC_ENTER_CRITICAL();\n'
                          '    memset(&iface->stream_stats, 0, sizeof(iface->stream_stats));\n'
                          '    UAC_EXIT_CRITICAL();\n\n'
                          '    // for RX, we just submit all the transfers')
    source = replace_once(source, '#include "sdkconfig.h"',
                          '#include "sdkconfig.h"\n#include "usbh_pcm_diag.h"')
    source = replace_once(source, '} uac_iface_t;',
                          '} uac_iface_t;\nstatic void _uac_capture_end(uac_iface_t *iface);')
    source = replace_once(source, 'static esp_err_t uac_host_interface_delete(uac_iface_t *uac_iface)\n{',
                          'static esp_err_t uac_host_interface_delete(uac_iface_t *uac_iface)\n{\n    _uac_capture_end(uac_iface);')
    source = replace_once(source, 'static esp_err_t uac_host_interface_release_and_free_transfer(uac_iface_t *iface)\n{',
                          'static esp_err_t uac_host_interface_release_and_free_transfer(uac_iface_t *iface)\n{\n    _uac_capture_end(iface);')
    source = replace_once(source, '    iface->state = UAC_INTERFACE_STATE_SUSPENDING;',
                          '    _uac_capture_end(iface);\n    iface->state = UAC_INTERFACE_STATE_SUSPENDING;')
    source = replace_once(source, '    iface->state = UAC_INTERFACE_STATE_ACTIVE;',
                          '    if (iface->dev_info.type == UAC_STREAM_TX) {\n'
                          '        _uac_capture_end(iface);\n'
                          '        iface->pcm_epoch = usbh_txpcm_new_epoch();\n'
                          '    }\n    iface->state = UAC_INTERFACE_STATE_ACTIVE;')
    source = replace_once(source, '    _uac_trace_stream_transfer(out_xfer);',
                          '    _uac_trace_stream_transfer(out_xfer);\n'
                          '    usbh_txpcm_complete(iface, iface->pcm_epoch, out_xfer);')
    marker = 'esp_err_t uac_host_device_start('
    return replace_once(source, marker, HELPER + marker)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=pathlib.Path)
    parser.add_argument('output', type=pathlib.Path)
    parser.add_argument('--hcd-source', type=pathlib.Path, required=True)
    args = parser.parse_args()
    check_hcd(args.hcd_source.read_text())
    result = patch(args.source.read_text())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if not args.output.exists() or args.output.read_text() != result:
        args.output.write_text(result)

if __name__ == '__main__':
    main()
