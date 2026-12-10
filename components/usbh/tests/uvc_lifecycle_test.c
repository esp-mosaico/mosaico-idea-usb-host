// SPDX-License-Identifier: Apache-2.0
// Exact production function bodies are included by uvc_lifecycle_test.py.
#include <setjmp.h>
#include <stdatomic.h>
#include "uvc_fixture.h"
#include "usbh.h"

#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_NO_MEM 0x101
#define UVC_HOST_ANY_VID 0
#define UVC_HOST_ANY_PID 0
#define MALLOC_CAP_SPIRAM 1
#define portMAX_DELAY 0xffffffffu
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) enter_mux(x)
#define portEXIT_CRITICAL(x) exit_mux(x)
typedef int portMUX_TYPE;
typedef void *SemaphoreHandle_t;
typedef void *QueueHandle_t;
typedef struct {
    void (*event_cb)(const uvc_host_stream_event_data_t *, void *);
    uvc_host_frame_callback_t frame_cb;
    void *user_ctx;
    struct { unsigned dev_addr, vid, pid, uvc_stream_index; } usb;
    uvc_host_stream_format_t vs_format;
    struct { unsigned number_of_frame_buffers, frame_size, frame_heap_caps, number_of_urbs, urb_size; } advanced;
} uvc_host_stream_config_t;

static void (*critical_hook)(void);
static void *hook_mux;
static void enter_mux(int *mux)
{
    if (critical_hook && hook_mux == mux) {
        void (*hook)(void) = critical_hook;
        critical_hook = NULL;
        hook(); // The other task ran immediately before this critical section.
    }
    assert(*mux == 0);
    *mux = 1;
}
static void exit_mux(int *mux) { assert(*mux == 1); *mux = 0; }

#include "uvc_lifecycle_state.inc"

static struct {
    portMUX_TYPE mux;
    atomic_bool streaming;
    usbh_frame_t pending;
    bool has_pending, started;
    void *task, *view_lock;
    int ready;
} c;
static uvc_stream_t old_driver, new_driver;
static uvc_host_frame_t f1, f2;
static unsigned stop_calls, start_calls, close_calls, open_calls, bulk_resets, returns, notices;
static bool close_fails, return_fails, start_fails, published_live;
static void (*start_hook)(void);
static uvc_host_stream_hdl_t returned_owner;
static jmp_buf queue_done;
static bool queue_full;
static ev_t queue_event;

static int xSemaphoreTake(void *sem, unsigned timeout) { (void)sem; (void)timeout; return 1; }
static void xSemaphoreGive(void *sem) { (void)sem; }
static void xTaskNotifyGive(void *task) { (void)task; }
static void usbh_changed(void) { notices++; }
static void usbh_dev_update(unsigned addr, unsigned caps, unsigned status, unsigned reason)
{ (void)addr; (void)caps; (void)status; (void)reason; }
static int xQueueSend(void *q, const void *ev, unsigned ticks)
{ (void)q; (void)ticks; queue_event = *(const ev_t *)ev; queue_full=true; return 1; }
static int xQueueReceive(void *q, void *ev, unsigned ticks)
{
    (void)q; (void)ticks;
    if (!queue_full) longjmp(queue_done, 1);
    *(ev_t *)ev=queue_event; queue_full=false; return 1;
}
static const char *esp_err_to_name(esp_err_t error) { (void)error; return "fixture"; }
static void publish_locked(void) { published_live = s.live; }
static bool pick_format(uint8_t addr, uint8_t index, uvc_host_stream_format_t *format)
{
    (void)addr; (void)index;
    *format=(uvc_host_stream_format_t){.h_res=640, .v_res=480, .fps=30, .format=UVC_VS_FORMAT_MJPEG};
    return true;
}
void usbh_uvc_bulk_reset(void) { bulk_resets++; }
esp_err_t uvc_host_stream_stop(uvc_host_stream_hdl_t stream)
{ assert(stream); stop_calls++; return ESP_OK; }
esp_err_t uvc_host_stream_close(uvc_host_stream_hdl_t stream)
{ assert(stream); close_calls++; return close_fails ? ESP_ERR_INVALID_STATE : ESP_OK; }
esp_err_t uvc_host_stream_open(const uvc_host_stream_config_t *cfg, unsigned timeout, uvc_host_stream_hdl_t *stream)
{ (void)cfg; (void)timeout; open_calls++; *stream=&new_driver; return ESP_OK; }
esp_err_t uvc_host_stream_start(uvc_host_stream_hdl_t stream)
{
    assert(stream); start_calls++;
    if (start_hook) { void (*hook)(void)=start_hook; start_hook=NULL; hook(); }
    return start_fails ? ESP_FAIL : ESP_OK;
}
esp_err_t uvc_host_frame_return(uvc_stream_t *stream, uvc_host_frame_t *frame)
{
    assert(stream && (frame == &f1 || frame == &f2));
    returned_owner=stream;
    if (return_fails) return ESP_FAIL;
    returns++; return ESP_OK;
}

#include "uvc_lifecycle_functions.inc"
#include "camera_mailbox_functions.inc"

static bool keep_frame(const usbh_frame_t *frame, void *ctx)
{ (void)frame; (void)ctx; return true; }
static void reset(void)
{
    memset(&s,0,sizeof(s)); memset(&c,0,sizeof(c));
    stop_calls=start_calls=close_calls=open_calls=bulk_resets=returns=notices=0;
    close_fails=return_fails=start_fails=published_live=queue_full=false;
    critical_hook=NULL;
    start_hook=NULL;
    s.hdl=&old_driver; s.live=true; s.cur=0; s.addr=1; s.epoch=1;
    s.lock=(void *)1;
    s.streams[0]=(cam_stream_t){.addr=1,.index=0,.usable=true}; s.n=1;
    s.cb=keep_frame;
    f1.vs_format=(uvc_host_stream_format_t){.h_res=640,.v_res=480,.format=UVC_VS_FORMAT_MJPEG};
    f2=f1;
}
static void close_retains_owner_until_loan_returns(void)
{
    reset();
    assert(frame_cb(&f1,(void *)1)==false); // One frame lent to a slow photo writer.
    assert(atomic_load(&s.held)==1);
    assert(close_locked()==ESP_ERR_INVALID_STATE);
    assert(s.hdl==&old_driver && s.closing && !s.live && !published_live);
    assert(atomic_load(&s.held)==1 && close_calls==0);
    // Any delay, including a NAND compaction longer than the old 570ms limit,
    // leaves exactly the same owner. A return failure must preserve the loan.
    return_fails=true;
    usbh_cam_frame_return(&f1);
    assert(atomic_load(&s.held)==1 && s.hdl==&old_driver);
    usbh_cam_frame_return(NULL);
    assert(atomic_load(&s.held)==1);
    return_fails=false;
    usbh_cam_frame_return(&f1);
    assert(returned_owner==&old_driver && atomic_load(&s.held)==0);
    assert(close_locked()==ESP_OK && s.hdl==NULL && !s.closing);
}
static void failed_driver_close_blocks_reopen(void)
{
    reset(); close_fails=true;
    assert(close_locked()==ESP_ERR_INVALID_STATE);
    assert(s.hdl==&old_driver && s.closing);
    assert(usbh_cam_start(0,keep_frame,NULL)==ESP_ERR_INVALID_STATE);
    assert(!open_calls && !bulk_resets && s.hdl==&old_driver);
    close_fails=false;
    assert(usbh_cam_start(0,keep_frame,NULL)==ESP_OK);
    assert(open_calls==1 && bulk_resets==1 && s.hdl==&new_driver && s.epoch==2);
}
static void stale_disconnect_and_frame_are_ignored(void)
{
    reset(); s.epoch=2; // The same pointer was reused by a later stream.
    const uvc_host_stream_event_data_t event={.type=UVC_HOST_DEVICE_DISCONNECTED,
                                             .device_disconnected={.stream_hdl=&old_driver}};
    stream_cb(&event,(void *)1);
    assert(queue_full && queue_event.epoch==1);
    if (!setjmp(queue_done)) uvc_task(NULL);
    assert(s.hdl==&old_driver && s.live && !close_calls);
    assert(frame_cb(&f1,(void *)1)==true && atomic_load(&s.held)==0);
}
static void stop_gate_prevents_late_mailbox_publish(void)
{
    reset(); s.cb=on_frame; c.streaming=true; c.started=true;
    critical_hook=stop_stream; hook_mux=&c.mux;
    bool returned_by_driver=frame_cb(&f1,(void *)1);
    if (returned_by_driver) uvc_host_frame_return(&old_driver,&f1);
    assert(returned_by_driver && !c.streaming && !c.has_pending && atomic_load(&s.held)==0);
    assert(s.hdl==&old_driver && s.closing); // Close saw the in-flight callback.
    assert(close_locked()==ESP_OK && s.hdl==NULL && returns==1);
    reset(); s.cb=on_frame; c.streaming=true; c.started=true;
    assert(frame_cb(&f1,(void *)1)==false && c.has_pending && atomic_load(&s.held)==1);
    stop_stream();
    assert(!c.has_pending && atomic_load(&s.held)==0 && s.hdl==NULL && returns==1);
}
static void stream_index_survives_compaction(void)
{
    reset(); s.addr=2; s.cur=2; s.n=3;
    s.streams[1]=(cam_stream_t){.addr=2,.index=0,.usable=true};
    s.streams[2]=(cam_stream_t){.addr=2,.index=1,.usable=true};
    usbh_uvc_gone(1);
    assert(s.n==2 && s.cur==1 && s.live && s.hdl==&old_driver);
}
static void bus_event(enum uvc_host_dev_event type, uint32_t epoch)
{
    const uvc_host_stream_event_data_t event={.type=type,
        .device_suspended_resumed={.stream_hdl=&old_driver}};
    stream_cb(&event,(void *)(uintptr_t)epoch);
}
static void bus_resume_preserves_stream_owner_and_format(void)
{
    reset();
    s.w=640; s.h=480; s.fps=30; s.jpeg=true;
    assert(!frame_cb(&f1,(void *)1) && atomic_load(&s.held)==1);
    bus_event(UVC_HOST_DEVICE_SUSPENDED,1);
    assert(s.suspended && s.live && !s.resume_pending);
    assert(frame_cb(&f2,(void *)1) && atomic_load(&s.held)==1);
    resume_locked();
    assert(!start_calls); // No control transfer while the root bus is asleep.
    bus_event(UVC_HOST_DEVICE_RESUMED,1);
    assert(!s.suspended && s.resume_pending && s.live);
    assert(frame_cb(&f2,(void *)1));
    resume_locked();
    assert(start_calls==1 && !s.resume_pending && s.live && s.cur==0);
    assert(s.hdl==&old_driver && s.epoch==1 && s.cb==keep_frame);
    assert(s.w==640 && s.h==480 && s.fps==30 && s.jpeg);
    assert(!open_calls && !close_calls && !stop_calls && !bulk_resets);
    assert(atomic_load(&s.held)==1);
    usbh_cam_frame_return(&f1);
    assert(returned_owner==&old_driver && atomic_load(&s.held)==0);
    bus_event(UVC_HOST_DEVICE_RESUMED,1); // Duplicate resume does not start twice.
    resume_locked();
    assert(start_calls==1);
}
static void bus_resume_honors_stop_and_stale_epoch(void)
{
    reset();
    bus_event(UVC_HOST_DEVICE_SUSPENDED,1);
    usbh_cam_stop();
    assert(!s.hdl && !stop_calls && close_calls==1);
    bus_event(UVC_HOST_DEVICE_RESUMED,1);
    resume_locked();
    assert(!start_calls && !s.live);
    reset(); s.epoch=2;
    bus_event(UVC_HOST_DEVICE_SUSPENDED,1);
    bus_event(UVC_HOST_DEVICE_RESUMED,1);
    resume_locked();
    assert(!s.suspended && !s.resume_pending && !start_calls && s.live);
    reset();
    bus_event(UVC_HOST_DEVICE_SUSPENDED,1);
    bus_event(UVC_HOST_DEVICE_RESUMED,1);
    start_fails=true;
    resume_locked(); resume_locked();
    assert(start_calls==2 && s.resume_pending && s.live);
    resume_locked();
    assert(start_calls==3 && !s.resume_pending && !s.live);
}
static void another_bus_cycle(void)
{
    bus_event(UVC_HOST_DEVICE_SUSPENDED,1);
    bus_event(UVC_HOST_DEVICE_RESUMED,1);
}
static void newer_bus_cycle_survives_inflight_restart(void)
{
    reset(); another_bus_cycle();
    start_hook=another_bus_cycle;
    resume_locked();
    assert(start_calls==1 && s.resume_pending && s.live);
    resume_locked();
    assert(start_calls==2 && !s.resume_pending && s.live);
}
int main(void)
{
    close_retains_owner_until_loan_returns();
    failed_driver_close_blocks_reopen();
    stale_disconnect_and_frame_are_ignored();
    stop_gate_prevents_late_mailbox_publish();
    stream_index_survives_compaction();
    bus_resume_preserves_stream_owner_and_format();
    bus_resume_honors_stop_and_stale_epoch();
    newer_bus_cycle_survives_inflight_restart();
    puts("PASS UVC lifecycle: retained loans/failed-close owner, stale epoch, atomic stop gate, bus resume preserves owner/format, stopped stream stays stopped");
    return 0;
}
