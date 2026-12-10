// SPDX-License-Identifier: Apache-2.0
// One-shot completed OUT PCM. Hooks run in tasks, never in an ISR.
#include "usbh_pcm_diag.h"
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "usb/usb_host.h"

#define TXPCM_SAMPLES 4096U
#define TXPCM_HEADER 32U
#define TXPCM_REPLY 512U
#define TXPCM_CHUNK (TXPCM_REPLY - TXPCM_HEADER)
#define TXPCM_TOKENS 16U
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "TXP1 format is s16le");
enum { P_IDLE, P_ARMING, P_ARMED, P_CAPTURING, P_FINALIZING, P_READY, P_READING };
enum { R_NONE, R_SUBMIT, R_TRANSFER, R_PACKET, R_SHORT, R_FORMAT, R_EPOCH,
       R_ORDER, R_UNTRACKED, R_OVERFLOW, R_CONCURRENT, R_LENGTH };
typedef struct {
    uint32_t seq, epoch, samples, rate, first_ticket, last_ticket, urbs;
    uint32_t errors[8]; /* submit, transfer, skipped, packet, short, zero, order, overflow */
    uint8_t bits, channels, subframe, address, interface_number, endpoint, reason;
    int64_t armed_us, first_us, last_us, done_us;
} pcm_meta_t;
typedef struct {
    const void *transfer;
    uint32_t seq, ticket, bytes, packets;
    bool used, returned, completed, copying;
} pcm_token_t;
static portMUX_TYPE s_pcm_lock = portMUX_INITIALIZER_UNLOCKED;
static atomic_uint s_pcm_state, s_pcm_seq, s_pcm_epochs;
static struct {
    pcm_meta_t meta;
    pcm_token_t tokens[TXPCM_TOKENS];
    const void *owner;
    uint32_t next_ticket, expected_ticket, pending_results;
    bool writer;
} s_pcm;
static EXT_RAM_BSS_ATTR int16_t s_pcm_samples[TXPCM_SAMPLES];

static bool pcm_active(unsigned state)
{
    return state == P_ARMED || state == P_CAPTURING || state == P_FINALIZING;
}
static void pcm_finish_locked(int64_t now)
{
    if (atomic_load_explicit(&s_pcm_state, memory_order_relaxed) == P_FINALIZING &&
        !s_pcm.writer && !s_pcm.pending_results) {
        s_pcm.meta.done_us = now;
        atomic_store_explicit(&s_pcm_state, P_READY, memory_order_release);
    }
}
static void pcm_abort_locked(unsigned reason, int64_t now)
{
    if (!s_pcm.meta.reason) {
        s_pcm.meta.reason = (uint8_t)reason;
    }
    atomic_store_explicit(&s_pcm_state, P_FINALIZING, memory_order_release);
    pcm_finish_locked(now);
}
static pcm_token_t *pcm_ticket_locked(usbh_txpcm_token_t id)
{
    for (unsigned i = 0; i < TXPCM_TOKENS; ++i) {
        pcm_token_t *token = &s_pcm.tokens[i];
        if (token->used && token->seq == id.seq && token->ticket == id.ticket) {
            return token;
        }
    }
    return NULL;
}
static void pcm_retire_locked(pcm_token_t *token)
{
    if (token && token->returned && token->completed && !token->copying) {
        token->used = false;
    }
}
uint32_t usbh_txpcm_new_epoch(void)
{
    uint32_t epoch = atomic_fetch_add_explicit(&s_pcm_epochs, 1, memory_order_relaxed) + 1;
    if (!epoch) {
        epoch = atomic_fetch_add_explicit(&s_pcm_epochs, 1, memory_order_relaxed) + 1;
    }
    return epoch;
}
void usbh_txpcm_stream_end(const void *owner, uint32_t epoch)
{
    if (!epoch || !pcm_active(atomic_load_explicit(&s_pcm_state, memory_order_acquire))) {
        return;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_pcm_lock);
    if (pcm_active(atomic_load(&s_pcm_state)) && (!s_pcm.owner || s_pcm.owner == owner)) {
        pcm_abort_locked(R_EPOCH, now);
    }
    portEXIT_CRITICAL(&s_pcm_lock);
}
usbh_txpcm_token_t usbh_txpcm_before_submit(const void *owner, uint32_t epoch, const void *opaque,
    uint32_t rate, uint16_t format, uint8_t bits, uint8_t channels, uint8_t subframe,
    uint8_t address, uint8_t interface_number)
{
    usbh_txpcm_token_t result = {0};
    unsigned state = atomic_load_explicit(&s_pcm_state, memory_order_acquire);
    if (state != P_ARMED && state != P_CAPTURING) {
        return result;
    }
    const usb_transfer_t *transfer = opaque;
    if (!transfer || (transfer->bEndpointAddress & 0x80)) {
        return result;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_pcm_lock);
    state = atomic_load(&s_pcm_state);
    if (state != P_ARMED && state != P_CAPTURING) {
        goto done;
    }
    if (!s_pcm.owner) {
        s_pcm.owner = owner;
        s_pcm.meta.epoch = epoch;
        s_pcm.meta.rate = rate;
        s_pcm.meta.bits = bits;
        s_pcm.meta.channels = channels;
        s_pcm.meta.subframe = subframe;
        s_pcm.meta.address = address;
        s_pcm.meta.interface_number = interface_number;
        s_pcm.meta.endpoint = transfer->bEndpointAddress;
    }
    if (s_pcm.owner != owner || s_pcm.meta.epoch != epoch || !epoch) {
        pcm_abort_locked(R_EPOCH, now);
        goto done;
    }
    if (format != 1 || rate != 48000 || bits != 16 || channels != 2 || subframe != 2) {
        pcm_abort_locked(R_FORMAT, now);
        goto done;
    }
    if (!transfer->data_buffer || transfer->num_bytes <= 0 ||
        transfer->num_bytes > transfer->data_buffer_size || (transfer->num_bytes & 3) ||
        transfer->num_isoc_packets <= 0 || transfer->num_isoc_packets > 64) {
        pcm_abort_locked(R_LENGTH, now);
        goto done;
    }
    pcm_token_t *slot = NULL;
    for (unsigned i = 0; i < TXPCM_TOKENS; ++i) {
        pcm_token_t *t = &s_pcm.tokens[i];
        if (t->used && t->transfer == transfer && !t->completed) {
            s_pcm.meta.errors[6]++;
            pcm_abort_locked(R_ORDER, now);
            goto done;
        }
        if (!t->used && !slot) {
            slot = t;
        }
    }
    if (!slot) {
        s_pcm.meta.errors[7]++;
        pcm_abort_locked(R_OVERFLOW, now);
        goto done;
    }
    uint32_t ticket = ++s_pcm.next_ticket;
    *slot = (pcm_token_t){.transfer = transfer, .seq = s_pcm.meta.seq, .ticket = ticket,
        .bytes = (uint32_t)transfer->num_bytes, .packets = (uint32_t)transfer->num_isoc_packets, .used = true};
    s_pcm.pending_results++;
    result = (usbh_txpcm_token_t){s_pcm.meta.seq, ticket};
 done:
    portEXIT_CRITICAL(&s_pcm_lock);
    return result;
}
void usbh_txpcm_submit_result(usbh_txpcm_token_t id, int result)
{
    if (!id.seq || !pcm_active(atomic_load_explicit(&s_pcm_state, memory_order_acquire))) {
        return;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_pcm_lock);
    if (pcm_active(atomic_load(&s_pcm_state)) && id.seq == s_pcm.meta.seq) {
        pcm_token_t *token = pcm_ticket_locked(id);
        if (token && !token->returned) {
            token->returned = true;
            s_pcm.pending_results--;
            if (result != 0) {
                s_pcm.meta.errors[0]++;
                token->completed = true;
                pcm_abort_locked(R_SUBMIT, now);
            }
            pcm_retire_locked(token);
            pcm_finish_locked(now);
        }
    }
    portEXIT_CRITICAL(&s_pcm_lock);
}
void usbh_txpcm_complete(const void *owner, uint32_t epoch, const void *opaque)
{
    if (!pcm_active(atomic_load_explicit(&s_pcm_state, memory_order_acquire))) {
        return;
    }
    const usb_transfer_t *transfer = opaque;
    if (!transfer || (transfer->bEndpointAddress & 0x80)) {
        return;
    }
    int64_t now = esp_timer_get_time();
    uint32_t base = 0, take = 0;
    usbh_txpcm_token_t id = {0};
    portENTER_CRITICAL(&s_pcm_lock);
    unsigned state = atomic_load(&s_pcm_state);
    if (!pcm_active(state) || !s_pcm.owner) {
        goto exit;
    }
    if (s_pcm.owner != owner || s_pcm.meta.epoch != epoch) {
        pcm_abort_locked(R_EPOCH, now);
        goto exit;
    }
    pcm_token_t *token = NULL;
    for (unsigned i = 0; i < TXPCM_TOKENS; ++i) {
        pcm_token_t *candidate = &s_pcm.tokens[i];
        if (candidate->used && candidate->transfer == transfer && !candidate->completed) {
            token = candidate;
            break;
        }
    }
    if (!token) {
        if (state == P_CAPTURING) {
            s_pcm.meta.errors[6]++;
            pcm_abort_locked(R_UNTRACKED, now);
        }
        goto exit;
    }
    token->completed = true;
    id = (usbh_txpcm_token_t){token->seq, token->ticket};
    if (state == P_FINALIZING) {
        pcm_retire_locked(token);
        pcm_finish_locked(now);
        goto exit;
    }
    if (s_pcm.writer) {
        pcm_abort_locked(R_CONCURRENT, now);
        goto exit;
    }
    if (token->ticket != s_pcm.expected_ticket) {
        s_pcm.meta.errors[6]++;
        pcm_abort_locked(R_ORDER, now);
        goto exit;
    }
    if (transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        s_pcm.meta.errors[1]++;
        pcm_abort_locked(R_TRANSFER, now);
        goto exit;
    }
    if (transfer->num_bytes != (int)token->bytes || transfer->num_isoc_packets != (int)token->packets) {
        pcm_abort_locked(R_LENGTH, now);
        goto exit;
    }
    uint32_t total = 0;
    for (int i = 0; i < transfer->num_isoc_packets; ++i) {
        const usb_isoc_packet_desc_t *packet = &transfer->isoc_packet_desc[i];
        if (packet->status != USB_TRANSFER_STATUS_COMPLETED) {
            s_pcm.meta.errors[packet->status == USB_TRANSFER_STATUS_SKIPPED ? 2 : 3]++;
            pcm_abort_locked(R_PACKET, now);
            goto exit;
        }
        if (!packet->actual_num_bytes) {
            s_pcm.meta.errors[5]++;
            pcm_abort_locked(R_SHORT, now);
            goto exit;
        }
        if (packet->num_bytes <= 0 || (packet->num_bytes & 3) ||
            packet->actual_num_bytes != packet->num_bytes || total > token->bytes ||
            (uint32_t)packet->num_bytes > token->bytes - total) {
            s_pcm.meta.errors[4]++;
            pcm_abort_locked(R_SHORT, now);
            goto exit;
        }
        total += (uint32_t)packet->num_bytes;
    }
    if (total != token->bytes) {
        pcm_abort_locked(R_LENGTH, now);
        goto exit;
    }
    base = s_pcm.meta.samples;
    take = total / 4;
    if (take > TXPCM_SAMPLES - base) {
        take = TXPCM_SAMPLES - base;
    }
    token->copying = true;
    s_pcm.writer = true;
    atomic_store_explicit(&s_pcm_state, P_CAPTURING, memory_order_release);
    portEXIT_CRITICAL(&s_pcm_lock);
    /* The actual callback owns this OUT buffer until this hook returns. */
    const uint8_t *source = transfer->data_buffer;
    for (uint32_t i = 0; i < take; ++i, source += 4) {
        s_pcm_samples[base + i] = (int16_t)((uint16_t)source[0] | (uint16_t)source[1] << 8);
    }
    portENTER_CRITICAL(&s_pcm_lock);
    token = pcm_ticket_locked(id);
    if (token) {
        token->copying = false;
    }
    s_pcm.writer = false;
    if (!s_pcm.meta.reason) {
        if (!base) {
            s_pcm.meta.first_us = now;
            s_pcm.meta.first_ticket = id.ticket;
        }
        s_pcm.meta.samples += take;
        s_pcm.meta.last_us = now;
        s_pcm.meta.last_ticket = id.ticket;
        s_pcm.meta.urbs++;
        s_pcm.expected_ticket++;
        if (s_pcm.meta.samples == TXPCM_SAMPLES) {
            atomic_store_explicit(&s_pcm_state, P_FINALIZING, memory_order_release);
        }
    }
    pcm_retire_locked(token);
    pcm_finish_locked(now);
 exit:
    portEXIT_CRITICAL(&s_pcm_lock);
}

static int pcm_error(char *out, size_t cap, const char *text)
{
    int n = snprintf(out, cap, "{\"ok\":false,\"error\":\"%s\"}", text);
    return n > 0 && (size_t)n < cap ? n : 0;
}
static bool pcm_uint(const char **input, uint32_t *out)
{
    const char *p = *input;
    while (*p == ' ') ++p;
    if (*p < '0' || *p > '9') return false;
    uint32_t value = 0;
    do {
        uint32_t digit = (uint32_t)(*p - '0');
        if (value > (UINT32_MAX - digit) / 10) return false;
        value = value * 10 + digit;
        ++p;
    } while (*p >= '0' && *p <= '9');
    if (*p && *p != ' ') return false;
    *input = p; *out = value; return true;
}
static void pcm_le32(uint8_t *out, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) out[i] = (uint8_t)(value >> (8 * i));
}
int usbh_txpcm_command(const char *command, char *out, size_t cap)
{
    if (!command || !out || !cap) return 0;
    if (cap > TXPCM_REPLY) cap = TXPCM_REPLY;
    if (!strcmp(command, "txpcm_arm")) {
        portENTER_CRITICAL(&s_pcm_lock);
        unsigned state = atomic_load(&s_pcm_state);
        if (state != P_IDLE && state != P_READY) {
            portEXIT_CRITICAL(&s_pcm_lock);
            return pcm_error(out, cap, "busy");
        }
        atomic_store(&s_pcm_state, P_ARMING);
        uint32_t seq = atomic_fetch_add(&s_pcm_seq, 1) + 1;
        if (!seq) seq = atomic_fetch_add(&s_pcm_seq, 1) + 1;
        portEXIT_CRITICAL(&s_pcm_lock);
        memset(&s_pcm, 0, sizeof(s_pcm));
        s_pcm.meta.seq = seq;
        s_pcm.meta.armed_us = esp_timer_get_time();
        s_pcm.expected_ticket = 1;
        atomic_store_explicit(&s_pcm_state, P_ARMED, memory_order_release);
        int n = snprintf(out, cap, "{\"ok\":true,\"state\":\"armed\",\"seq\":%lu,\"target\":4096}", (unsigned long)seq);
        return n > 0 && (size_t)n < cap ? n : 0;
    }
    if (!strcmp(command, "txpcm_info")) {
        static const char *const states[] = {"idle","arming","armed","capturing","finalizing","ready","reading"};
        static const char *const reasons[] = {"none","submit","transfer","packet","short","format","epoch","order","untracked","overflow","concurrent","length"};
        portENTER_CRITICAL(&s_pcm_lock);
        unsigned state = atomic_load(&s_pcm_state);
        if (state != P_READY) {
            uint32_t seq = atomic_load(&s_pcm_seq);
            portEXIT_CRITICAL(&s_pcm_lock);
            int n = snprintf(out, cap, "{\"ok\":true,\"state\":\"%s\",\"seq\":%lu}", states[state], (unsigned long)seq);
            return n > 0 && (size_t)n < cap ? n : 0;
        }
        atomic_store(&s_pcm_state, P_READING);
        portEXIT_CRITICAL(&s_pcm_lock);
        pcm_meta_t m = s_pcm.meta;
        int n = snprintf(out, cap,
            "{\"ok\":true,\"state\":\"ready\",\"seq\":%lu,\"valid\":%s,\"reason\":\"%s\","
            "\"rate\":%lu,\"bits\":%u,\"wire_ch\":%u,\"subframe\":%u,\"format\":\"s16le-left\","
            "\"target\":4096,\"samples\":%lu,\"bytes\":%lu,\"epoch\":%lu,\"endpoint\":[%u,%u,%u],"
            "\"tickets\":[%lu,%lu],\"urbs\":%lu,\"time_us\":[%lld,%lld,%lld,%lld],"
            "\"errors\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu],"
            "\"schema\":\"txpcm/1\"}",
            (unsigned long)m.seq, !m.reason && m.samples == TXPCM_SAMPLES ? "true" : "false", reasons[m.reason],
            (unsigned long)m.rate, m.bits, m.channels, m.subframe, (unsigned long)m.samples,
            (unsigned long)(m.samples * 2), (unsigned long)m.epoch, m.address, m.interface_number, m.endpoint,
            (unsigned long)m.first_ticket, (unsigned long)m.last_ticket, (unsigned long)m.urbs,
            (long long)m.armed_us, (long long)m.first_us, (long long)m.last_us, (long long)m.done_us,
            (unsigned long)m.errors[0],(unsigned long)m.errors[1],(unsigned long)m.errors[2],(unsigned long)m.errors[3],
            (unsigned long)m.errors[4],(unsigned long)m.errors[5],(unsigned long)m.errors[6],(unsigned long)m.errors[7]);
        atomic_store_explicit(&s_pcm_state, P_READY, memory_order_release);
        return n > 0 && (size_t)n < cap ? n : 0;
    }
    if (strncmp(command, "txpcm_read ", 11)) return pcm_error(out, cap, "unknown_command");
    const char *p = command + 11;
    uint32_t seq, offset, bytes;
    if (!pcm_uint(&p,&seq) || !pcm_uint(&p,&offset) || !pcm_uint(&p,&bytes)) return pcm_error(out,cap,"invalid_argument");
    while (*p == ' ') ++p;
    if (*p || !bytes || bytes > TXPCM_CHUNK || (bytes & 1) || (offset & 1)) return pcm_error(out,cap,"range");
    if (TXPCM_HEADER + bytes > cap) return pcm_error(out,cap,"response_capacity");
    portENTER_CRITICAL(&s_pcm_lock);
    if (atomic_load(&s_pcm_state) != P_READY) {
        portEXIT_CRITICAL(&s_pcm_lock); return pcm_error(out,cap,"not_ready");
    }
    if (seq != s_pcm.meta.seq) {
        portEXIT_CRITICAL(&s_pcm_lock); return pcm_error(out,cap,"stale_sequence");
    }
    uint32_t total = s_pcm.meta.samples * 2;
    if (offset > total || bytes > total - offset) {
        portEXIT_CRITICAL(&s_pcm_lock); return pcm_error(out,cap,"range");
    }
    atomic_store(&s_pcm_state,P_READING);
    uint32_t epoch = s_pcm.meta.epoch, rate = s_pcm.meta.rate, samples = s_pcm.meta.samples;
    portEXIT_CRITICAL(&s_pcm_lock);
    uint8_t *response = (uint8_t *)out;
    memcpy(response,"TXP1",4);
    const uint32_t header[] = {seq,epoch,rate,samples,offset,bytes,1};
    for (unsigned i = 0; i < 7; ++i) pcm_le32(response+4+4*i,header[i]);
    memcpy(response+TXPCM_HEADER,(const uint8_t *)s_pcm_samples+offset,bytes);
    atomic_store_explicit(&s_pcm_state,P_READY,memory_order_release);
    return (int)(TXPCM_HEADER+bytes);
}
