// SPDX-License-Identifier: Apache-2.0
// Actual UAC callers/transaction under a controlled app-versus-client overlap.
#include <errno.h>
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../components/usbh/include/usbh_pcm_diag.h"

typedef int esp_err_t;
typedef uint32_t TickType_t;
typedef void *uac_host_device_handle_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_ARG, ESP_ERR_NOT_FOUND, ESP_ERR_NOT_FINISHED };
enum { USB_TRANSFER_STATUS_COMPLETED, USB_TRANSFER_STATUS_SKIPPED, USB_TRANSFER_STATUS_ERROR,
       USB_TRANSFER_STATUS_NO_DEVICE, USB_TRANSFER_STATUS_CANCELED };
enum { UAC_INTERFACE_STATE_IDLE, UAC_INTERFACE_STATE_ACTIVE };
enum { UAC_HOST_DEVICE_EVENT_RX_DONE, UAC_HOST_DEVICE_EVENT_TX_DONE, UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR };
enum { UAC_STREAM_RX, UAC_STREAM_TX, UAC_TYPE_I_PCM = 1 };
#define portTICK_PERIOD_MS 1
#define portMAX_DELAY UINT32_MAX
#define DEFAULT_CTRL_XFER_TIMEOUT_MS 1000
#define USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK 0x80
#define unlikely(x) (x)
#define TAG "uac-order"
#define UAC_RETURN_ON_FALSE(x, e, ...) do { if (!(x)) return (e); } while (0)
#define UAC_RETURN_ON_INVALID_ARG(x) UAC_RETURN_ON_FALSE((x), ESP_ERR_INVALID_ARG, "")
#define UAC_RETURN_ON_ERROR(x, ...) do { esp_err_t err_ = (x); if (err_) return err_; } while (0)

static atomic_uint checks, ticks;
static _Thread_local unsigned mutex_depth, critical_depth, actor;
static const char *scenario;
#define CHECK_MSG(x, msg) do { atomic_fetch_add(&checks, 1); if (!(x)) { fprintf(stderr, "FAIL %s: %s line%d\n", scenario, msg, __LINE__); exit(21); } } while (0)
#define CHECK(x) CHECK_MSG((x), #x)
static pthread_mutex_t critical = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t schedule = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static atomic_bool a_paused, release_a, b_attempt, b_blocked, b_enqueued;
static bool pause_submission;
static esp_err_t submit_result;
static char last_log[1024];
static unsigned enqueued[8], enqueued_count;
static atomic_uint notifications;
static uint8_t queued_pcm[4096];
static size_t queued_bytes;

static void flag(atomic_bool *p)
{
    CHECK(!pthread_mutex_lock(&schedule)); atomic_store(p, true);
    CHECK(!pthread_cond_broadcast(&changed)); CHECK(!pthread_mutex_unlock(&schedule));
}
static void wait_flag(atomic_bool *p)
{
    struct timespec end;
    CHECK(!clock_gettime(CLOCK_REALTIME, &end)); end.tv_sec += 3;
    CHECK(!pthread_mutex_lock(&schedule));
    while (!atomic_load(p)) CHECK(!pthread_cond_timedwait(&changed, &schedule, &end));
    CHECK(!pthread_mutex_unlock(&schedule));
}
static void enter_critical(void) { CHECK(!critical_depth); CHECK(!pthread_mutex_lock(&critical)); critical_depth = 1; }
static void leave_critical(void) { CHECK(critical_depth == 1); critical_depth = 0; CHECK(!pthread_mutex_unlock(&critical)); }
#define UAC_ENTER_CRITICAL() enter_critical()
#define UAC_EXIT_CRITICAL() leave_critical()
#define ESP_LOGD(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static void log_message(const char *tag, const char *fmt, ...)
{
    (void)tag; CHECK_MSG(!critical_depth && !mutex_depth, "logging outside transaction locks");
    va_list args; va_start(args, fmt); vsnprintf(last_log, sizeof(last_log), fmt, args); va_end(args);
}
#define ESP_LOGI(...) log_message(__VA_ARGS__)
#define ESP_LOGE(...) log_message(__VA_ARGS__)

typedef struct { int num_bytes, actual_num_bytes, status; } usb_isoc_packet_desc_t;
typedef struct usb_transfer {
    uint8_t data_buffer[768];
    int data_buffer_size, num_bytes, actual_num_bytes, status, num_isoc_packets;
    uint8_t bEndpointAddress;
    void *context;
    usb_isoc_packet_desc_t isoc_packet_desc[3];
    unsigned id;
} usb_transfer_t;
typedef struct { pthread_mutex_t lock; uint8_t data[4096]; size_t length; } ring_t;
typedef struct { uint16_t format; uint8_t channels, subframe_size, bit_resolution; } format_t;
typedef format_t uac_host_dev_alt_param_t;
typedef struct { format_t dev_alt_param; uint32_t cur_sampling_freq; uint8_t ep_addr; } alt_t;
typedef struct { uint8_t addr; } device_t;
#include "uac_stats.inc"
typedef struct {
    unsigned state;
    uint8_t xfer_num, packet_num, cur_alt;
    uint32_t packet_size, packet_frame_size, packet_size_frac, packet_frac_accum, packet_time_base;
    size_t ringbuf_threshold;
    ring_t *ringbuf;
    pthread_mutex_t *ringbuf_mutex;
    usb_transfer_t **xfer_list, **free_xfer_list;
    uint32_t pcm_epoch;
    uac_stream_stats_t stream_stats;
    device_t *parent;
    alt_t *iface_alt;
    struct { uint8_t iface_num, type; } dev_info;
} uac_iface_t;
static uac_iface_t iface;
static ring_t ring = {.lock = PTHREAD_MUTEX_INITIALIZER};
static pthread_mutex_t ring_mutex = PTHREAD_MUTEX_INITIALIZER;
static usb_transfer_t transfers[2], *active[2], *available[2];
static alt_t alt;
static device_t device;

static TickType_t xTaskGetTickCount(void) { return atomic_load(&ticks); }
static const char *esp_err_to_name(esp_err_t e) { return e ? "test-submit-error" : "ESP_OK"; }
static void xSemaphoreTake(pthread_mutex_t *m, TickType_t timeout)
{
    CHECK(timeout == portMAX_DELAY && !mutex_depth && !critical_depth);
    if (actor == 2 && pause_submission) {
        int error = pthread_mutex_trylock(m);
        CHECK(error == 0 || error == EBUSY);
        atomic_store(&b_blocked, error == EBUSY); flag(&b_attempt);
        if (error == EBUSY) CHECK(!pthread_mutex_lock(m));
    } else CHECK(!pthread_mutex_lock(m));
    mutex_depth = 1;
}
static void xSemaphoreGive(pthread_mutex_t *m)
{ CHECK(mutex_depth == 1); mutex_depth = 0; CHECK(!pthread_mutex_unlock(m)); }
static size_t _ring_buffer_get_len(ring_t *r)
{ CHECK(!pthread_mutex_lock(&r->lock)); size_t n = r->length; CHECK(!pthread_mutex_unlock(&r->lock)); return n; }
static esp_err_t _ring_buffer_push(ring_t *r, uint8_t *bytes, size_t n, TickType_t timeout)
{
    (void)timeout; CHECK(!pthread_mutex_lock(&r->lock)); CHECK(n <= sizeof(r->data) - r->length);
    memcpy(r->data + r->length, bytes, n); r->length += n;
    CHECK(!pthread_mutex_unlock(&r->lock)); return ESP_OK;
}
static esp_err_t _ring_buffer_pop(ring_t *r, uint8_t *bytes, size_t n, size_t *got, TickType_t timeout)
{
    (void)timeout; CHECK(mutex_depth == 1); CHECK(!pthread_mutex_lock(&r->lock)); CHECK(n <= r->length);
    memcpy(bytes, r->data, n); memmove(r->data, r->data + n, r->length - n); r->length -= n; *got = n;
    CHECK(!pthread_mutex_unlock(&r->lock)); return ESP_OK;
}
static esp_err_t usb_host_transfer_submit(usb_transfer_t *t)
{
    CHECK(!critical_depth); CHECK(t->num_bytes == 576 && enqueued_count < 8);
    if (submit_result) return submit_result;
    CHECK(!pthread_mutex_lock(&schedule));
    enqueued[enqueued_count++] = t->id;
    memcpy(queued_pcm + queued_bytes, t->data_buffer, (size_t)t->num_bytes); queued_bytes += (size_t)t->num_bytes;
    CHECK(!pthread_mutex_unlock(&schedule));
    if (actor == 2) flag(&b_enqueued);
    return ESP_OK;
}
static void uac_host_user_interface_callback(uac_iface_t *f, int event)
{ CHECK(f == &iface && event >= 0 && event <= 2); CHECK_MSG(!mutex_depth && !critical_depth, "callback outside transaction locks"); ++notifications; }
static uac_iface_t *get_iface_by_handle(void *h) { return h; }
static esp_err_t uac_host_interface_try_lock(uac_iface_t *f, unsigned timeout) { (void)timeout; CHECK(f == &iface); return ESP_OK; }
static void uac_host_interface_unlock(uac_iface_t *f) { CHECK(f == &iface); }
uint32_t usbh_txpcm_new_epoch(void) { return 1; }
void usbh_txpcm_stream_end(const void *owner, uint32_t epoch) { (void)owner; (void)epoch; }
usbh_txpcm_token_t usbh_txpcm_before_submit(const void *owner, uint32_t epoch, const void *transfer,
    uint32_t rate, uint16_t format, uint8_t bits, uint8_t channels, uint8_t subframe, uint8_t addr, uint8_t number)
{
    (void)owner; (void)epoch; (void)transfer; (void)rate; (void)format; (void)bits;
    (void)channels; (void)subframe; (void)addr; (void)number;
    // Model a legal scheduler preemption after the actual PCM trace, before SDK submit.
    if (actor == 1 && pause_submission) { flag(&a_paused); wait_flag(&release_a); }
    return (usbh_txpcm_token_t){0};
}
void usbh_txpcm_submit_result(usbh_txpcm_token_t token, int result) { (void)token; (void)result; }
void usbh_txpcm_complete(const void *owner, uint32_t epoch, const void *transfer) { (void)owner; (void)epoch; (void)transfer; }
#include "uac_functions.inc"

static void pcm(uint8_t *buffer, unsigned first)
{
    for (unsigned n = 0; n < 144; ++n) {
        int16_t v = (int16_t)((first + n) * 2);
        for (unsigned c = 0; c < 2; ++c) {
            buffer[n * 4 + c * 2] = (uint8_t)v;
            buffer[n * 4 + c * 2 + 1] = (uint8_t)((uint16_t)v >> 8);
        }
    }
}
static void setup(void)
{
    memset(&iface, 0, sizeof(iface)); memset(transfers, 0, sizeof(transfers)); memset(&alt, 0, sizeof(alt));
    active[0] = &transfers[0]; active[1] = NULL; available[0] = NULL; available[1] = &transfers[1];
    iface.state = UAC_INTERFACE_STATE_ACTIVE; iface.xfer_num = 2; iface.packet_num = 3;
    iface.packet_size = 192; iface.packet_frame_size = 4; iface.packet_time_base = 8000;
    iface.ringbuf = &ring; iface.ringbuf_mutex = &ring_mutex; iface.xfer_list = active; iface.free_xfer_list = available;
    iface.parent = &device; iface.iface_alt = &alt; alt.dev_alt_param = (format_t){UAC_TYPE_I_PCM, 2, 2, 16};
    alt.cur_sampling_freq = 48000; iface.dev_info.type = UAC_STREAM_TX;
    for (unsigned n = 0; n < 2; ++n) {
        transfers[n].id = n + 1; transfers[n].context = &iface; transfers[n].num_bytes = 576;
        transfers[n].data_buffer_size = 768; transfers[n].num_isoc_packets = 3;
        transfers[n].status = USB_TRANSFER_STATUS_COMPLETED;
        for (unsigned j = 0; j < 3; ++j) transfers[n].isoc_packet_desc[j] = (usb_isoc_packet_desc_t){192, 192, USB_TRANSFER_STATUS_COMPLETED};
    }
    ring.length = queued_bytes = enqueued_count = notifications = 0; submit_result = ESP_OK;
    atomic_store(&ticks, 0); atomic_store(&a_paused, false); atomic_store(&release_a, false);
    atomic_store(&b_attempt, false); atomic_store(&b_blocked, false); atomic_store(&b_enqueued, false);
    pause_submission = false; actor = 0; last_log[0] = 0;
}
static void *callback_thread(void *arg) { (void)arg; actor = 1; stream_tx_xfer_done(&transfers[0]); return NULL; }
static void *application_thread(void *arg)
{ (void)arg; actor = 2; uint8_t bytes[576]; pcm(bytes, 144); CHECK(uac_host_device_write(&iface, bytes, sizeof(bytes), 0) == ESP_OK); return NULL; }
static void order_case(void)
{
    scenario = "actual app/callback enqueue order"; setup(); pause_submission = true;
    uint8_t first[576]; pcm(first, 0); CHECK(_ring_buffer_push(&ring, first, sizeof(first), 0) == ESP_OK);
    pthread_t a, b; CHECK(!pthread_create(&a, NULL, callback_thread, NULL)); wait_flag(&a_paused);
    CHECK(!pthread_create(&b, NULL, application_thread, NULL)); wait_flag(&b_attempt);
    // If B acquired the old unlocked transaction, force it to enqueue first.
    // If B blocks on the corrected transaction, release A to make progress.
    if (!atomic_load(&b_blocked)) wait_flag(&b_enqueued);
    flag(&release_a); CHECK(!pthread_join(a, NULL)); CHECK(!pthread_join(b, NULL));
    CHECK(iface.stream_stats.pcm_samples == 288 && iface.stream_stats.pcm_jumps == 0);
    printf("OBSERVED trace_jumps=%u enqueue=[%u,%u] B_blocked=%u\n", iface.stream_stats.pcm_jumps, enqueued[0], enqueued[1], atomic_load(&b_blocked)); fflush(stdout);
    CHECK_MSG(enqueued_count == 2 && enqueued[0] == 1 && enqueued[1] == 2, "PCM consumption order differs from real submit entry order");
    uint8_t expected[1152]; pcm(expected, 0); pcm(expected + 576, 144);
    CHECK(queued_bytes == sizeof(expected) && !memcmp(queued_pcm, expected, sizeof(expected)));
    CHECK(active[0] == &transfers[0] && active[1] == &transfers[1] && !available[0] && !available[1]);
}
static void failure_case(void)
{
    scenario = "failed submit retains reusable ownership"; setup(); submit_result = ESP_ERR_INVALID_STATE;
    uint8_t first[576]; pcm(first, 0); CHECK(_ring_buffer_push(&ring, first, sizeof(first), 0) == ESP_OK);
    stream_tx_xfer_submit(&transfers[0]);
    CHECK(iface.stream_stats.submit_failed == 1 && !enqueued_count && !ring.length);
    CHECK(iface.stream_stats.urbs == 0 && iface.stream_stats.packets == 0 && iface.stream_stats.bytes == 0);
    CHECK_MSG(!active[0] && available[0] == &transfers[0], "failed submit lost reusable URB owner");
    CHECK(!mutex_depth && !critical_depth);
}
static void inflight_case(void)
{
    scenario = "already in-flight buffer cannot become free"; setup(); submit_result = ESP_ERR_NOT_FINISHED;
    uint8_t first[576]; pcm(first, 0); CHECK(_ring_buffer_push(&ring, first, sizeof(first), 0) == ESP_OK);
    stream_tx_xfer_submit(&transfers[0]);
    CHECK(!enqueued_count && iface.stream_stats.submit_failed == 1);
    CHECK(active[0] == &transfers[0] && !available[0]);
    CHECK(!mutex_depth && !critical_depth);
}
static void starvation_case(void)
{
    scenario = "starvation keeps accumulator and owner"; setup(); iface.packet_frac_accum = 123; iface.packet_size_frac = 7;
    stream_tx_xfer_submit(&transfers[0]); CHECK(iface.packet_frac_accum == 123 && !enqueued_count);
    CHECK(!active[0] && available[0] == &transfers[0]); CHECK(!mutex_depth && !critical_depth);
}
static void gap_case(void)
{
    scenario = "completion gap across five-second bins"; setup();
    atomic_store(&ticks, 10); _uac_trace_stream_transfer(&transfers[0]);
    atomic_store(&ticks, 5010); _uac_trace_stream_transfer(&transfers[0]);
    CHECK(strstr(last_log, "max_gap 5000 ms"));
    atomic_store(&ticks, 5087); _uac_trace_stream_transfer(&transfers[0]);
    CHECK_MSG(iface.stream_stats.max_gap_ms == 77, "cross-bin completion gap omitted");
    setup(); atomic_store(&ticks, 0); _uac_trace_stream_transfer(&transfers[0]);
    atomic_store(&ticks, 77); _uac_trace_stream_transfer(&transfers[0]);
    CHECK(iface.stream_stats.max_gap_ms == 77);
    setup(); atomic_store(&ticks, UINT32_MAX - 10); _uac_trace_stream_transfer(&transfers[0]);
    atomic_store(&ticks, 20); _uac_trace_stream_transfer(&transfers[0]);
    CHECK(iface.stream_stats.max_gap_ms == 31);
}
int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "order")) order_case();
    else if (argc == 2 && !strcmp(argv[1], "failure")) failure_case();
    else if (argc == 2 && !strcmp(argv[1], "gap")) gap_case();
    else { order_case(); failure_case(); inflight_case(); starvation_case(); gap_case(); }
    printf("PASS %u actual-UAC submit/order/ownership/gap checks\n", atomic_load(&checks)); return 0;
}
