// SPDX-License-Identifier: Apache-2.0
#include "app_audio_codec_private.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

#include "esp_audio_simple_dec.h"
#include "esp_heap_caps.h"
#include "esp_mp3_dec.h"
#include "esp_opus_dec.h"
#include "esp_random.h"

// The pinned Espressif archive exports these public libopus APIs, but omits
// opus.h. Keep this small ABI declaration aligned with Xiph's public opus.h:
// https://opus-codec.org/docs/opus_api-1.5/group__opus__encoder.html
// No private Espressif encoder handle layout is used.
typedef struct OpusEncoder OpusEncoder;
_Static_assert(sizeof(int) == 4 && sizeof(int16_t) == 2, "Unsupported libopus integer ABI");
extern OpusEncoder *opus_encoder_create(int rate, int channels, int application, int *error);
extern int opus_encoder_ctl(OpusEncoder *encoder, int request, ...);
extern int opus_encode(OpusEncoder *encoder, const int16_t *pcm, int frame_size, unsigned char *data, int max_bytes);
extern void opus_encoder_destroy(OpusEncoder *encoder);

enum {
    OPUS_APPLICATION_VOIP_VALUE = 2048,
    OPUS_SET_BITRATE_REQUEST_VALUE = 4002,
    OPUS_SET_VBR_REQUEST_VALUE = 4006,
    OPUS_SET_COMPLEXITY_REQUEST_VALUE = 4010,
    OPUS_SET_FEC_REQUEST_VALUE = 4012,
    OPUS_SET_DTX_REQUEST_VALUE = 4016,
    OPUS_GET_LOOKAHEAD_REQUEST_VALUE = 4027,
    RECORD_RATE = 16000,
    RECORD_SAMPLES = 320,
    RECORD_BITRATE = 24000,
    PAGE_PACKETS = 10,
    PAGE_SEGMENTS = 64,
    PAGE_BODY = 2048,
    OPUS_PACKET_MAX = 16384,
    PCM_MAX = 48000 * 2 * 2 * 120 / 1000,
    MP3_INPUT = 4096,
    MP3_STEPS = 64,
    DECODE_STEPS = 2048
};

struct app_audio_encoder {
    FILE *file;
    OpusEncoder *opus;
    esp_err_t error;
    uint64_t input_samples, encoded_samples;
    uint32_t serial, sequence;
    uint16_t pre_skip;
    int lookahead;
    size_t pcm_used, body_used, segments;
    unsigned packets;
    int16_t pcm[RECORD_SAMPLES];
    uint8_t packet[1275];
    uint8_t lacing[PAGE_SEGMENTS];
    uint8_t page[27 + PAGE_SEGMENTS + PAGE_BODY];
};

struct app_audio_decoder {
    FILE *file;
    pac_probe_t probe;
    esp_audio_simple_dec_handle_t mp3;
    void *opus;
    esp_err_t error;
    uint8_t *pcm, *input, *packet;
    size_t pcm_size, pcm_offset, input_size, input_offset, packet_size;
    uint32_t bytes_left;
    uint64_t skip, output_samples;
    float gain;
    bool eof;
    uint8_t ogg_header[282];
    unsigned ogg_segments, ogg_segment, ogg_packets;
    uint32_t ogg_sequence, ogg_crc, ogg_expected_crc;
    bool ogg_started, ogg_eos;
};

static void *zalloc(size_t bytes)
{
    void *p = pac_alloc(bytes);
    if (p) {
        memset(p, 0, bytes);
    }
    return p;
}

static esp_err_t audio_error(esp_audio_err_t error)
{
    if (error == ESP_AUDIO_ERR_OK) {
        return ESP_OK;
    }
    if (error == ESP_AUDIO_ERR_MEM_LACK) {
        return ESP_ERR_NO_MEM;
    }
    return error == ESP_AUDIO_ERR_NOT_SUPPORT ? ESP_ERR_NOT_SUPPORTED : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t write_page(app_audio_encoder_t *e, uint8_t flags, uint64_t granule)
{
    const size_t header_bytes = 27 + e->segments;
    uint8_t *page = e->page;
    memmove(page + header_bytes, page + 27 + PAGE_SEGMENTS, e->body_used);
    memset(page, 0, 27);
    memcpy(page, "OggS", 4);
    page[5] = flags;
    pac_put_le64(page + 6, granule);
    pac_put_le32(page + 14, e->serial);
    pac_put_le32(page + 18, e->sequence++);
    page[26] = (uint8_t)e->segments;
    memcpy(page + 27, e->lacing, e->segments);
    const size_t bytes = header_bytes + e->body_used;
    pac_put_le32(page + 22, pac_ogg_crc(page, bytes));
    const bool ok = fwrite(page, 1, bytes, e->file) == bytes;
    e->segments = e->body_used = e->packets = 0;
    if (!ok) {
        e->error = ESP_FAIL;
    }
    return ok ? ESP_OK : ESP_FAIL;
}

static esp_err_t page_append(app_audio_encoder_t *e, const uint8_t *packet, size_t bytes)
{
    const size_t segments = bytes / 255 + 1;
    if (bytes > PAGE_BODY - e->body_used || segments > PAGE_SEGMENTS - e->segments) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(e->page + 27 + PAGE_SEGMENTS + e->body_used, packet, bytes);
    e->body_used += bytes;
    size_t left = bytes;
    while (left >= 255) {
        e->lacing[e->segments++] = 255;
        left -= 255;
    }
    e->lacing[e->segments++] = (uint8_t)left;
    e->packets++;
    return ESP_OK;
}

static esp_err_t encode_frame(app_audio_encoder_t *e)
{
    // Keep one complete page until the next packet arrives, so close can set EOS
    // and trim the final granule without rewriting the start of a LittleFS file.
    if (e->packets == PAGE_PACKETS) {
        esp_err_t err = write_page(e, 0, e->encoded_samples * 3);
        if (err != ESP_OK) {
            return err;
        }
    }
    const int bytes = opus_encode(e->opus, e->pcm, RECORD_SAMPLES, e->packet, sizeof(e->packet));
    if (bytes <= 0 || (size_t)bytes > sizeof(e->packet)) {
        return ESP_FAIL;
    }
    esp_err_t err = page_append(e, e->packet, (size_t)bytes);
    if (err == ESP_OK) {
        e->encoded_samples += RECORD_SAMPLES;
        e->pcm_used = 0;
    }
    return err;
}

esp_err_t app_audio_encoder_open(FILE *file, app_audio_encoder_t **out)
{
    if (out) {
        *out = NULL;
    }
    if (!file || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    app_audio_encoder_t *e = zalloc(sizeof(*e));
    if (!e) {
        return ESP_ERR_NO_MEM;
    }
    e->file = file;
    e->serial = esp_random();
    int opus_error = 0;
    e->opus = opus_encoder_create(RECORD_RATE, 1, OPUS_APPLICATION_VOIP_VALUE, &opus_error);
    esp_err_t err = opus_error == -7 ? ESP_ERR_NO_MEM : ESP_FAIL;
    if (!e->opus || opus_error ||
            opus_encoder_ctl(e->opus, OPUS_SET_BITRATE_REQUEST_VALUE, RECORD_BITRATE) ||
            opus_encoder_ctl(e->opus, OPUS_SET_VBR_REQUEST_VALUE, 0) ||
            opus_encoder_ctl(e->opus, OPUS_SET_COMPLEXITY_REQUEST_VALUE, 0) ||
            opus_encoder_ctl(e->opus, OPUS_SET_FEC_REQUEST_VALUE, 0) ||
            opus_encoder_ctl(e->opus, OPUS_SET_DTX_REQUEST_VALUE, 0) ||
            opus_encoder_ctl(e->opus, OPUS_GET_LOOKAHEAD_REQUEST_VALUE, &e->lookahead) ||
            e->lookahead < 0 || e->lookahead > UINT16_MAX / 3) {
        goto fail;
    }
    e->pre_skip = (uint16_t)(e->lookahead * 3);
    uint8_t head[19] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 1};
    head[10] = (uint8_t)e->pre_skip;
    head[11] = (uint8_t)(e->pre_skip >> 8);
    pac_put_le32(head + 12, RECORD_RATE);
    err = page_append(e, head, sizeof(head));
    if (err == ESP_OK) {
        err = write_page(e, 2, 0);
    }
    uint8_t tags[20] = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 4, 0, 0, 0, 'P', 'L', 'U', 'G'};
    if (err == ESP_OK) {
        err = page_append(e, tags, sizeof(tags));
    }
    if (err == ESP_OK) {
        err = write_page(e, 0, 0);
    }
    if (err == ESP_OK) {
        *out = e;
        return ESP_OK;
    }
fail:
    if (e->opus) {
        opus_encoder_destroy(e->opus);
    }
    heap_caps_free(e);
    return err;
}

esp_err_t app_audio_encoder_write(app_audio_encoder_t *e, const int16_t *pcm, size_t samples)
{
    if (!e || (!pcm && samples)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (e->error != ESP_OK) {
        return e->error;
    }
    if (samples > (UINT64_MAX / 3) - e->input_samples - (unsigned)e->lookahead) {
        return ESP_ERR_INVALID_SIZE;
    }
    while (samples) {
        const size_t room = RECORD_SAMPLES - e->pcm_used;
        const size_t n = samples < room ? samples : room;
        memcpy(e->pcm + e->pcm_used, pcm, n * sizeof(*pcm));
        e->pcm_used += n;
        e->input_samples += n;
        pcm += n;
        samples -= n;
        if (e->pcm_used == RECORD_SAMPLES) {
            e->error = encode_frame(e);
            if (e->error != ESP_OK) {
                return e->error;
            }
        }
    }
    return ESP_OK;
}

esp_err_t app_audio_encoder_close(app_audio_encoder_t *e)
{
    if (!e) {
        return ESP_ERR_INVALID_ARG;
    }
    // Cover both the partial final frame and the encoder's measured delay.
    const uint64_t required = e->input_samples + (unsigned)e->lookahead;
    while (e->error == ESP_OK && e->encoded_samples < required) {
        memset(e->pcm + e->pcm_used, 0, (RECORD_SAMPLES - e->pcm_used) * sizeof(e->pcm[0]));
        e->error = encode_frame(e);
    }
    // Even an empty take has one legal packet carrying only encoder padding.
    if (e->error == ESP_OK && !e->packets) {
        memset(e->pcm, 0, sizeof(e->pcm));
        e->error = encode_frame(e);
    }
    if (e->error == ESP_OK) {
        e->error = write_page(e, 4, e->pre_skip + e->input_samples * 3);
    }
    if (e->error == ESP_OK && fflush(e->file)) {
        e->error = ESP_FAIL;
    }
    const esp_err_t err = e->error;
    opus_encoder_destroy(e->opus);
    heap_caps_free(e);
    return err;
}

static esp_err_t decoder_bytes(app_audio_decoder_t *d, void *buffer, size_t bytes)
{
    if (bytes > d->bytes_left) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (fread(buffer, 1, bytes, d->file) != bytes) {
        return ESP_FAIL;
    }
    d->bytes_left -= (uint32_t)bytes;
    return ESP_OK;
}

static esp_err_t ogg_page(app_audio_decoder_t *d)
{
    if (!d->bytes_left) {
        return d->packet_size ? ESP_ERR_INVALID_RESPONSE : ESP_ERR_NOT_FOUND;
    }
    if (d->ogg_eos) {
        return ESP_ERR_NOT_SUPPORTED; // Chained logical streams are not supported.
    }
    uint8_t *h = d->ogg_header;
    esp_err_t err = decoder_bytes(d, h, 27);
    if (err != ESP_OK) {
        return err;
    }
    const bool continuation = d->packet_size != 0;
    if (memcmp(h, "OggS", 4) || h[4] || (h[5] & ~7U) || pac_le32(h + 14) != d->probe.serial ||
            pac_le32(h + 18) != d->ogg_sequence++ || ((h[5] & 1) != (unsigned)continuation) ||
            (!d->ogg_started ? h[5] != 2 : (h[5] & 2) != 0)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    d->ogg_started = true;
    d->ogg_segments = h[26];
    d->ogg_segment = 0;
    err = decoder_bytes(d, h + 27, d->ogg_segments);
    if (err != ESP_OK) {
        return err;
    }
    d->ogg_expected_crc = pac_le32(h + 22);
    d->ogg_crc = pac_ogg_crc(h, 27 + d->ogg_segments);
    d->ogg_eos = (h[5] & 4) != 0;
    size_t body_bytes = 0;
    for (unsigned i = 0; i < d->ogg_segments; i++) {
        body_bytes += h[27 + i];
    }
    if (body_bytes > d->bytes_left || (d->ogg_eos && body_bytes != d->bytes_left)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (d->ogg_eos) {
        const uint64_t granule = pac_le64(h + 6);
        if (granule == UINT64_MAX || granule < d->probe.pre_skip ||
                granule - d->probe.pre_skip < d->output_samples ||
                (d->probe.end_known && granule - d->probe.pre_skip != d->probe.pcm_samples)) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        d->probe.pcm_samples = granule - d->probe.pre_skip;
        d->probe.end_known = true;
    }
    if (!d->ogg_segments && d->ogg_crc != d->ogg_expected_crc) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static esp_err_t ogg_packet(app_audio_decoder_t *d)
{
    d->packet_size = 0;
    for (unsigned steps = 0; steps < DECODE_STEPS; steps++) {
        if (d->ogg_segment == d->ogg_segments) {
            esp_err_t err = ogg_page(d);
            if (err != ESP_OK) {
                return err;
            }
            if (!d->ogg_segments) {
                continue;
            }
        }
        const size_t n = d->ogg_header[27 + d->ogg_segment++];
        if (n > OPUS_PACKET_MAX - d->packet_size) {
            return ESP_ERR_INVALID_SIZE;
        }
        esp_err_t err = decoder_bytes(d, d->packet + d->packet_size, n);
        if (err != ESP_OK) {
            return err;
        }
        d->ogg_crc = pac_ogg_crc_update(d->ogg_crc, d->packet + d->packet_size, n);
        d->packet_size += n;
        if (d->ogg_segment == d->ogg_segments &&
                (d->ogg_crc != d->ogg_expected_crc || (d->ogg_eos && n == 255))) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (n < 255) {
            return d->packet_size ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
        }
    }
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t opus_fill(app_audio_decoder_t *d)
{
    for (unsigned steps = 0; steps < DECODE_STEPS; steps++) {
        if (d->ogg_packets >= 2 && d->probe.end_known && d->output_samples == d->probe.pcm_samples) {
            d->eof = true;
            return ESP_OK;
        }
        esp_err_t err = ogg_packet(d);
        if (err == ESP_ERR_NOT_FOUND) {
            d->eof = true;
            if (d->ogg_packets < 2) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            return d->probe.end_known && d->output_samples < d->probe.pcm_samples ?
                   ESP_ERR_INVALID_RESPONSE : ESP_OK;
        }
        if (err != ESP_OK) {
            return err;
        }
        if (d->ogg_packets++ == 0) {
            if (d->packet_size != 19 || memcmp(d->packet, "OpusHead", 8)) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            continue;
        }
        if (d->ogg_packets == 2) {
            if (d->packet_size < 16 || memcmp(d->packet, "OpusTags", 8)) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            continue;
        }
        esp_audio_dec_in_raw_t raw = {.buffer = d->packet, .len = (uint32_t)d->packet_size};
        esp_audio_dec_out_frame_t pcm = {.buffer = d->pcm, .len = PCM_MAX};
        esp_audio_dec_info_t info = {0};
        const esp_audio_err_t result = esp_opus_dec_decode(d->opus, &raw, &pcm, &info);
        if (result != ESP_AUDIO_ERR_OK) {
            return audio_error(result);
        }
        const unsigned align = d->probe.info.channels * 2U;
        if (raw.consumed != raw.len || pcm.decoded_size > PCM_MAX || pcm.decoded_size % align ||
                info.sample_rate != 48000 || info.channel != d->probe.info.channels || info.bits_per_sample != 16) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        size_t samples = pcm.decoded_size / align;
        const size_t skip = d->skip < samples ? (size_t)d->skip : samples;
        d->skip -= skip;
        samples -= skip;
        d->pcm_offset = skip * align;
        if (d->probe.end_known && samples > d->probe.pcm_samples - d->output_samples) {
            samples = (size_t)(d->probe.pcm_samples - d->output_samples);
        }
        d->output_samples += samples;
        d->pcm_size = d->pcm_offset + samples * align;
        if (samples && d->gain != 1.0f) {
            int16_t *values = (int16_t *)(d->pcm + d->pcm_offset);
            for (size_t i = 0; i < samples * d->probe.info.channels; i++) {
                const float value = values[i] * d->gain;
                values[i] = value > 32767.0f ? INT16_MAX : value < -32768.0f ? INT16_MIN : (int16_t)value;
            }
        }
        if (samples) {
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t mp3_refill(app_audio_decoder_t *d)
{
    if (d->input_offset) {
        memmove(d->input, d->input + d->input_offset, d->input_size - d->input_offset);
        d->input_size -= d->input_offset;
        d->input_offset = 0;
    }
    const size_t room = MP3_INPUT - d->input_size;
    const size_t want = d->bytes_left < room ? d->bytes_left : room;
    if (!want) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    esp_err_t err = decoder_bytes(d, d->input + d->input_size, want);
    if (err == ESP_OK) {
        d->input_size += want;
    }
    return err;
}

static esp_err_t mp3_fill(app_audio_decoder_t *d)
{
    for (unsigned steps = 0; steps < MP3_STEPS; steps++) {
        if (d->input_offset == d->input_size && d->bytes_left) {
            esp_err_t err = mp3_refill(d);
            if (err != ESP_OK) {
                return err;
            }
        }
        esp_audio_simple_dec_raw_t raw = {
            .buffer = d->input + d->input_offset,
            .len = (uint32_t)(d->input_size - d->input_offset),
            .eos = !d->bytes_left,
        };
        esp_audio_simple_dec_out_t pcm = {.buffer = d->pcm, .len = PCM_MAX};
        const esp_audio_err_t result = esp_audio_simple_dec_process(d->mp3, &raw, &pcm);
        if (raw.consumed > raw.len || pcm.decoded_size > PCM_MAX) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (result == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            // The fixed buffer already holds the largest supported 120 ms stereo Opus frame.
            return ESP_ERR_INVALID_SIZE;
        }
        if (result != ESP_AUDIO_ERR_OK && result != ESP_AUDIO_ERR_DATA_LACK && result != ESP_AUDIO_ERR_CONTINUE) {
            return audio_error(result);
        }
        d->input_offset += raw.consumed;
        if (pcm.decoded_size) {
            esp_audio_simple_dec_info_t info;
            if (esp_audio_simple_dec_get_info(d->mp3, &info) != ESP_AUDIO_ERR_OK ||
                    info.sample_rate != d->probe.info.rate || info.channel != d->probe.info.channels ||
                    info.bits_per_sample != 16 || pcm.decoded_size % (info.channel * 2U)) {
                return ESP_ERR_NOT_SUPPORTED;
            }
            d->pcm_offset = 0;
            d->pcm_size = pcm.decoded_size;
            return ESP_OK;
        }
        if (!raw.consumed) {
            if (!d->bytes_left) {
                // EOS has been offered once with all remaining bytes; cached data was drained.
                d->eof = true;
                return ESP_OK;
            }
            esp_err_t err = mp3_refill(d);
            if (err != ESP_OK) {
                return err;
            }
        }
    }
    return ESP_ERR_INVALID_RESPONSE;
}

void app_audio_decoder_close(app_audio_decoder_t *d)
{
    if (!d) {
        return;
    }
    if (d->mp3) {
        esp_audio_simple_dec_close(d->mp3);
    }
    if (d->opus) {
        esp_opus_dec_close(d->opus);
    }
    heap_caps_free(d->pcm);
    heap_caps_free(d->input);
    heap_caps_free(d->packet);
    heap_caps_free(d);
}

esp_err_t app_audio_decoder_open(FILE *file, const char *filename, app_audio_decoder_t **out, app_audio_info_t *info)
{
    if (out) {
        *out = NULL;
    }
    if (info) {
        memset(info, 0, sizeof(*info));
    }
    if (!file || !filename || !out || !info) {
        return ESP_ERR_INVALID_ARG;
    }
    app_audio_decoder_t *d = zalloc(sizeof(*d));
    if (!d) {
        return ESP_ERR_NO_MEM;
    }
    d->file = file;
    esp_err_t err = pac_probe(file, filename, &d->probe);
    if (err != ESP_OK) {
        goto fail;
    }
    d->bytes_left = d->probe.format == PAC_OPUS ? (uint32_t)d->probe.file_size : d->probe.data_bytes;
    if (fseek(file, d->probe.format == PAC_OPUS ? 0 : d->probe.data_offset, SEEK_SET)) {
        err = ESP_FAIL;
        goto fail;
    }
    if (d->probe.format != PAC_WAV) {
        d->pcm = pac_alloc(PCM_MAX);
        if (!d->pcm) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
    }
    if (d->probe.format == PAC_MP3) {
        const esp_audio_err_t registered = esp_mp3_dec_register();
        if (registered != ESP_AUDIO_ERR_OK && registered != ESP_AUDIO_ERR_ALREADY_EXIST) {
            err = audio_error(registered);
            goto fail;
        }
        esp_audio_simple_dec_cfg_t cfg = {.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3, .use_frame_dec = false};
        err = audio_error(esp_audio_simple_dec_open(&cfg, &d->mp3));
        if (err != ESP_OK) {
            goto fail;
        }
        d->input = pac_alloc(MP3_INPUT);
        if (!d->input) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
        err = mp3_fill(d);
        if (err != ESP_OK || !d->pcm_size) {
            if (err == ESP_OK) {
                err = ESP_ERR_INVALID_RESPONSE;
            }
            goto fail;
        }
    } else if (d->probe.format == PAC_OPUS) {
        d->packet = pac_alloc(OPUS_PACKET_MAX);
        if (!d->packet) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
        esp_opus_dec_cfg_t cfg = ESP_OPUS_DEC_CONFIG_DEFAULT();
        cfg.sample_rate = 48000;
        cfg.channel = d->probe.info.channels;
        cfg.frame_duration = ESP_OPUS_DEC_FRAME_DURATION_120_MS;
        cfg.self_delimited = false;
        err = audio_error(esp_opus_dec_open(&cfg, sizeof(cfg), &d->opus));
        if (err != ESP_OK) {
            goto fail;
        }
        d->skip = d->probe.pre_skip;
        d->gain = d->probe.gain_q8 ? powf(10.0f, (float)d->probe.gain_q8 / (20.0f * 256.0f)) : 1.0f;
        err = opus_fill(d);
        if (err != ESP_OK) {
            goto fail;
        }
    }
    *info = d->probe.info;
    *out = d;
    return ESP_OK;
fail:
    app_audio_decoder_close(d);
    return err;
}

esp_err_t app_audio_decoder_read(app_audio_decoder_t *d, int16_t *pcm, size_t byte_capacity, size_t *got)
{
    if (got) {
        *got = 0;
    }
    if (!d || !pcm || !got || byte_capacity < d->probe.info.channels * 2U) {
        return ESP_ERR_INVALID_ARG;
    }
    if (d->error != ESP_OK) {
        return d->error;
    }
    const size_t align = d->probe.info.channels * 2U;
    byte_capacity -= byte_capacity % align;
    if (d->probe.format == PAC_WAV) {
        const size_t n = d->bytes_left < byte_capacity ? d->bytes_left : byte_capacity;
        d->error = decoder_bytes(d, pcm, n);
        if (d->error == ESP_OK) {
            *got = n;
        }
        return d->error;
    }
    if (d->pcm_offset == d->pcm_size && !d->eof) {
        d->pcm_offset = d->pcm_size = 0;
        d->error = d->probe.format == PAC_MP3 ? mp3_fill(d) : opus_fill(d);
        if (d->error != ESP_OK) {
            return d->error;
        }
    }
    const size_t available = d->pcm_size - d->pcm_offset;
    const size_t n = available < byte_capacity ? available : byte_capacity;
    memcpy(pcm, d->pcm + d->pcm_offset, n);
    d->pcm_offset += n;
    *got = n;
    return ESP_OK;
}
