// SPDX-License-Identifier: Apache-2.0
#include "app_audio_codec_private.h"

#include <limits.h>
#include <string.h>
#include <strings.h>

#include "esp_heap_caps.h"

#define PROBE_SCAN (64U * 1024U)

void *pac_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
}

uint32_t pac_ogg_crc_update(uint32_t crc, const uint8_t *p, size_t bytes)
{
    while (bytes--) {
        crc ^= (uint32_t)*p++ << 24;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc << 1) ^ ((crc & UINT32_C(0x80000000)) ? UINT32_C(0x04c11db7) : 0);
        }
    }
    return crc;
}

uint32_t pac_ogg_crc(const uint8_t *page, size_t bytes)
{
    if (bytes <= 22) {
        return pac_ogg_crc_update(0, page, bytes);
    }
    static const uint8_t zero[4] = {0};
    uint32_t crc = pac_ogg_crc_update(0, page, 22);
    size_t skip = bytes - 22 < 4 ? bytes - 22 : 4;
    crc = pac_ogg_crc_update(crc, zero, skip);
    return bytes > 26 ? pac_ogg_crc_update(crc, page + 26, bytes - 26) : crc;
}

static bool read_at(FILE *file, long offset, void *buffer, size_t bytes)
{
    return fseek(file, offset, SEEK_SET) == 0 && fread(buffer, 1, bytes, file) == bytes;
}

static uint32_t duration(uint64_t samples, uint32_t rate)
{
    const uint64_t ms = rate ? (samples / rate) * 1000 + (samples % rate) * 1000 / rate : 0;
    return ms <= UINT32_MAX ? (uint32_t)ms : UINT32_MAX;
}

static esp_err_t wav_probe(FILE *file, pac_probe_t *p)
{
    uint8_t head[16];
    if (p->file_size < 12 || !read_at(file, 0, head, 12) || memcmp(head, "RIFF", 4) ||
            memcmp(head + 8, "WAVE", 4)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    bool have_fmt = false;
    long offset = 12;
    for (unsigned chunks = 0; chunks < 256 && offset <= p->file_size - 8; chunks++) {
        if (!read_at(file, offset, head, 8)) {
            return ESP_FAIL;
        }
        const uint32_t bytes = pac_le32(head + 4);
        offset += 8;
        const uint32_t available = (uint32_t)(p->file_size - offset);
        if (!memcmp(head, "fmt ", 4)) {
            if (bytes < 16 || bytes > available || fread(head, 1, 16, file) != 16) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            const uint16_t channels = pac_le16(head + 2), bits = pac_le16(head + 14);
            const uint32_t rate = pac_le32(head + 4);
            if (pac_le16(head) != 1 || bits != 16 || channels < 1 || channels > 2 || rate < 8000 ||
                    rate > 96000 || pac_le16(head + 12) != channels * 2 ||
                    pac_le32(head + 8) != rate * channels * 2) {
                return ESP_ERR_NOT_SUPPORTED;
            }
            p->info = (app_audio_info_t){.rate = rate, .channels = (uint8_t)channels, .bits = 16};
            have_fmt = true;
        } else if (!memcmp(head, "data", 4)) {
            if (!have_fmt) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            // Existing streaming WAVs declare UINT32_MAX; only real file bytes can be read.
            p->data_offset = offset;
            p->data_bytes = bytes < available ? bytes : available;
            p->data_bytes -= p->data_bytes % (p->info.channels * 2U);
            p->pcm_samples = p->data_bytes / (p->info.channels * 2U);
            p->info.duration_ms = duration(p->pcm_samples, p->info.rate);
            p->end_known = true;
            return ESP_OK;
        }
        const uint64_t next = (uint64_t)(uint32_t)offset + bytes + (bytes & 1U);
        if (next > (uint32_t)p->file_size || next > LONG_MAX) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        offset = (long)next;
    }
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t opus_probe(FILE *file, pac_probe_t *p)
{
    uint8_t head[47];
    if (p->file_size < 47 || !read_at(file, 0, head, 27) || memcmp(head, "OggS", 4) || head[4] ||
            head[5] != 2 || pac_le32(head + 18) || head[26] != 1 ||
            fread(head + 27, 1, 20, file) != 20 || head[27] != 19 || memcmp(head + 28, "OpusHead", 8) ||
            head[36] != 1 || head[37] < 1 || head[37] > 2 || head[46] != 0 ||
            pac_ogg_crc(head, 47) != pac_le32(head + 22)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    p->info = (app_audio_info_t){.rate = 48000, .channels = head[37], .bits = 16};
    p->serial = pac_le32(head + 14);
    p->pre_skip = pac_le16(head + 38);
    p->gain_q8 = (int16_t)pac_le16(head + 44);
    const size_t bytes = (uint32_t)p->file_size < PROBE_SCAN ? (size_t)p->file_size : PROBE_SCAN;
    uint8_t *tail = pac_alloc(bytes);
    if (!tail) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_OK;
    if (!read_at(file, p->file_size - (long)bytes, tail, bytes)) {
        err = ESP_FAIL;
    } else {
        // A complete EOS page must fit the bounded tail window (Ogg's maximum page is 65307 bytes).
        for (size_t i = 0; i + 27 <= bytes; i++) {
            const uint8_t *page = tail + i;
            if (memcmp(page, "OggS", 4) || page[4] || !(page[5] & 4) ||
                    pac_le32(page + 14) != p->serial || i + 27U + page[26] > bytes) {
                continue;
            }
            size_t page_bytes = 27U + page[26];
            for (unsigned seg = 0; seg < page[26]; seg++) {
                page_bytes += page[27 + seg];
            }
            if (i + page_bytes != bytes || pac_ogg_crc(page, page_bytes) != pac_le32(page + 22)) {
                continue;
            }
            const uint64_t granule = pac_le64(page + 6);
            if (granule == UINT64_MAX || granule < p->pre_skip ||
                    granule > (uint64_t)(uint32_t)p->file_size * 5760 + p->pre_skip) {
                err = ESP_ERR_INVALID_RESPONSE;
                break;
            }
            p->pcm_samples = granule - p->pre_skip;
            p->end_known = true;
            p->info.duration_ms = duration(p->pcm_samples, 48000);
            break;
        }
    }
    heap_caps_free(tail);
    return err;
}

typedef struct {
    uint32_t rate;
    uint16_t samples;
    uint16_t bytes;
    uint8_t channels;
    uint8_t version;
    uint8_t layer;
    bool crc;
} mp3_frame_t;

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static bool mp3_header(const uint8_t *p, mp3_frame_t *f)
{
    const uint32_t h = be32(p);
    const unsigned version = (h >> 19) & 3U, layer = (h >> 17) & 3U;
    const unsigned bi = (h >> 12) & 15U, si = (h >> 10) & 3U;
    if ((h & UINT32_C(0xffe00000)) != UINT32_C(0xffe00000) || version == 1 || !layer ||
            !bi || bi == 15 || si == 3) {
        return false;
    }
    static const uint16_t rates[3] = {44100, 48000, 32000};
    static const uint16_t bitrates[2][3][14] = {
        {{32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
         {32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384},
         {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}},
        {{32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256},
         {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160},
         {8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}}
    };
    f->version = (uint8_t)version;
    f->layer = (uint8_t)(4 - layer);
    f->rate = rates[si] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    f->channels = ((h >> 6) & 3U) == 3 ? 1 : 2;
    f->crc = !(h & (1U << 16));
    f->samples = layer == 3 ? 384 : layer == 1 && version != 3 ? 576 : 1152;
    const uint32_t bitrate = bitrates[version == 3 ? 0 : 1][f->layer - 1][bi - 1] * 1000U;
    const unsigned padding = (h >> 9) & 1U;
    f->bytes = (uint16_t)(layer == 3 ? (12 * bitrate / f->rate + padding) * 4 :
                         ((layer == 1 && version != 3 ? 72 : 144) * bitrate / f->rate + padding));
    return f->bytes >= 4;
}

static esp_err_t mp3_probe(FILE *file, pac_probe_t *p)
{
    uint8_t head[10];
    long start = 0;
    if (p->file_size < 4 || !read_at(file, 0, head, (size_t)p->file_size < 10 ? (size_t)p->file_size : 10)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!memcmp(head, "ID3", 3)) {
        if (p->file_size < 10 || head[3] < 2 || head[3] > 4 || ((head[6] | head[7] | head[8] | head[9]) & 0x80)) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        const uint32_t tag_bytes = ((uint32_t)head[6] << 21) | ((uint32_t)head[7] << 14) |
                                   ((uint32_t)head[8] << 7) | head[9];
        const uint32_t skip = 10U + tag_bytes + (head[3] == 4 && (head[5] & 0x10) ? 10U : 0U);
        if (skip > (uint32_t)p->file_size) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        start = (long)skip;
    }
    size_t scan_bytes = (size_t)(p->file_size - start);
    if (scan_bytes > PROBE_SCAN) {
        scan_bytes = PROBE_SCAN;
    }
    uint8_t *scan = pac_alloc(scan_bytes ? scan_bytes : 1);
    if (!scan) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_ERR_INVALID_RESPONSE;
    if (!read_at(file, start, scan, scan_bytes)) {
        err = ESP_FAIL;
        goto done;
    }
    for (size_t i = 0; i + 4 <= scan_bytes; i++) {
        mp3_frame_t frame, next;
        if (!mp3_header(scan + i, &frame) || i + frame.bytes > scan_bytes) {
            continue;
        }
        // Require a second consistent frame when one exists, avoiding false sync inside tags.
        const size_t n = i + frame.bytes;
        if (start + (long)n + 4 <= p->file_size &&
                (n + 4 > scan_bytes || !mp3_header(scan + n, &next) || next.rate != frame.rate ||
                 next.channels != frame.channels || next.layer != frame.layer)) {
            continue;
        }
        p->data_offset = start + (long)i;
        p->data_bytes = (uint32_t)(p->file_size - p->data_offset);
        p->info = (app_audio_info_t){.rate = frame.rate, .channels = frame.channels, .bits = 16};
        const uint8_t *packet = scan + i;
        uint32_t frames = 0, trim = 0;
        if (frame.layer == 3) {
            size_t xing = 4U + (frame.crc ? 2U : 0U) +
                          (frame.version == 3 ? (frame.channels == 1 ? 17U : 32U) :
                                               (frame.channels == 1 ? 9U : 17U));
            if (xing + 8 <= frame.bytes && (!memcmp(packet + xing, "Xing", 4) || !memcmp(packet + xing, "Info", 4))) {
                const uint32_t flags = be32(packet + xing + 4);
                size_t at = xing + 8;
                if ((flags & 1) && at + 4 <= frame.bytes) {
                    frames = be32(packet + at);
                    at += 4;
                }
                at += (flags & 2) ? 4 : 0;
                at += (flags & 4) ? 100 : 0;
                at += (flags & 8) ? 4 : 0;
                if (at + 24 <= frame.bytes && (!memcmp(packet + at, "LAME", 4) ||
                        !memcmp(packet + at, "Lavc", 4) || !memcmp(packet + at, "Lavf", 4))) {
                    trim = ((uint32_t)packet[at + 21] << 4) + (packet[at + 22] >> 4) +
                           (((uint32_t)packet[at + 22] & 15U) << 8) + packet[at + 23];
                }
            }
            if (!frames && frame.bytes >= 54 && !memcmp(packet + 36, "VBRI", 4)) {
                frames = be32(packet + 50);
            }
        }
        if (frames) {
            const uint64_t samples = (uint64_t)frames * frame.samples;
            if (samples > trim) {
                p->info.duration_ms = duration(samples - trim, frame.rate);
            }
        }
        err = ESP_OK;
        break;
    }
done:
    heap_caps_free(scan);
    return err;
}

esp_err_t pac_probe(FILE *file, const char *filename, pac_probe_t *p)
{
    if (!file || !filename || !p) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(p, 0, sizeof(*p));
    if (fseek(file, 0, SEEK_END) || (p->file_size = ftell(file)) < 0 || (uint64_t)p->file_size > UINT32_MAX) {
        return ESP_FAIL;
    }
    const char *ext = strrchr(filename, '.');
    if (!ext) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!strcasecmp(ext, ".wav")) {
        p->format = PAC_WAV;
        return wav_probe(file, p);
    }
    if (!strcasecmp(ext, ".mp3")) {
        p->format = PAC_MP3;
        return mp3_probe(file, p);
    }
    if (!strcasecmp(ext, ".opus") || !strcasecmp(ext, ".ogg")) {
        p->format = PAC_OPUS;
        return opus_probe(file, p);
    }
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t app_audio_file_info(FILE *file, const char *filename, app_audio_info_t *info)
{
    if (info) {
        memset(info, 0, sizeof(*info));
    }
    if (!file || !filename || !info) {
        return ESP_ERR_INVALID_ARG;
    }
    fpos_t position;
    if (fgetpos(file, &position)) {
        return ESP_FAIL;
    }
    pac_probe_t probe;
    esp_err_t err = pac_probe(file, filename, &probe);
    if (fsetpos(file, &position)) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        *info = probe.info;
    }
    return err;
}
