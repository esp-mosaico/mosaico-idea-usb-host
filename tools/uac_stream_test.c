// SPDX-License-Identifier: Apache-2.0
// Execute the production RX/TX completion paths with real packet buffers.
#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../components/usbh/include/usbh_pcm_diag.h"

typedef int esp_err_t;
typedef uint32_t TickType_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_ARG, ESP_ERR_NOT_FOUND, ESP_ERR_NOT_FINISHED };
enum { USB_TRANSFER_STATUS_COMPLETED, USB_TRANSFER_STATUS_SKIPPED, USB_TRANSFER_STATUS_ERROR,
       USB_TRANSFER_STATUS_NO_DEVICE, USB_TRANSFER_STATUS_CANCELED };
enum { UAC_INTERFACE_STATE_IDLE, UAC_INTERFACE_STATE_ACTIVE, UAC_INTERFACE_STATE_READY };
enum { UAC_HOST_DEVICE_EVENT_RX_DONE, UAC_HOST_DEVICE_EVENT_TX_DONE, UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR };
enum { UAC_STREAM_RX, UAC_STREAM_TX, UAC_TYPE_I_PCM=1 };
#define portTICK_PERIOD_MS 1
#define portMAX_DELAY UINT32_MAX
#define USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK 0x80
#define USB_B_ENDPOINT_ADDRESS_EP_NUM_MASK 0x0f
#define DEFAULT_ISOC_XFER_TIMEOUT_MS 1000
#define unlikely(x) (x)
#define TAG "uac-test"
#define UAC_RETURN_ON_FALSE(condition,error,...) do { if (!(condition)) return (error); } while (0)
#define UAC_RETURN_ON_INVALID_ARG(value) UAC_RETURN_ON_FALSE((value),ESP_ERR_INVALID_ARG,"")
#define UAC_RETURN_ON_ERROR(call,...) do { esp_err_t e_=(call); if(e_) return e_; } while (0)

static unsigned checks, critical_depth, mutex_depth, submit_calls, notifications[3];
static esp_err_t submit_result;
static TickType_t clock_ticks;
static char info_log[1024], error_log[1024];
static const char *scenario;
static bool corrupt_pop_left;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr,"FAIL %s line %d: %s\n",scenario,__LINE__,#x); exit(1); } } while (0)
#define UAC_ENTER_CRITICAL() do { critical_depth++; } while (0)
#define UAC_EXIT_CRITICAL() do { CHECK(critical_depth); critical_depth--; } while (0)
#define ESP_LOGD(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static void log_message(char *buffer, const char *tag, const char *format, ...)
{
    CHECK(critical_depth==0);
    (void)tag;
    va_list args;
    va_start(args,format);
    vsnprintf(buffer,1024,format,args);
    va_end(args);
}
#define ESP_LOGI(...) log_message(info_log,__VA_ARGS__)
#define ESP_LOGE(...) log_message(error_log,__VA_ARGS__)

typedef struct { int num_bytes, actual_num_bytes, status; } usb_isoc_packet_desc_t;
typedef struct usb_transfer usb_transfer_t;
struct usb_transfer {
    uint8_t data_buffer[4096];
    int data_buffer_size, num_bytes, actual_num_bytes, status, num_isoc_packets;
    uint8_t bEndpointAddress;
    void *context;
    void *device_handle;
    void (*callback)(usb_transfer_t *);
    unsigned timeout_ms;
    usb_isoc_packet_desc_t isoc_packet_desc[64];
};

typedef struct { uint8_t bytes[8]; } usb_setup_packet_t;
typedef usb_setup_packet_t uac_cs_request_t;
#define USB_SETUP_PACKET_INIT_SET_INTERFACE(request,iface,alt) memset((request),0,sizeof(*(request)))

#include "uac_stream_stats.inc"

typedef struct {
    uint8_t data[8192];
    size_t length;
} fake_ring_t;
typedef struct { uint16_t format; uint8_t channels,subframe_size,bit_resolution; } uac_host_dev_alt_param_t;
typedef struct {
    uac_host_dev_alt_param_t dev_alt_param;
    uint8_t ep_addr;
    uint16_t ep_mps;
    uint32_t cur_sampling_freq;
    bool freq_ctrl_supported;
} uac_iface_alt_t;
typedef struct { void *dev_hdl; uint8_t addr; } uac_device_t;
typedef struct {
    unsigned state;
    uint8_t xfer_num, packet_num, cur_alt;
    uint32_t packet_size, packet_frame_size, packet_size_frac, packet_frac_accum, packet_time_base;
    size_t ringbuf_size, ringbuf_threshold;
    fake_ring_t *ringbuf;
    void *ringbuf_mutex;
    usb_transfer_t **xfer_list, **free_xfer_list;
    uint32_t pcm_epoch;
    uac_stream_stats_t stream_stats;
    uac_device_t *parent;
    uac_iface_alt_t *iface_alt;
    struct { uint8_t iface_num,type; } dev_info;
} uac_iface_t;

static TickType_t xTaskGetTickCount(void) { return clock_ticks; }
static const char *esp_err_to_name(esp_err_t error) { return error ? "test-submit-error" : "ESP_OK"; }
static esp_err_t usb_host_transfer_submit(usb_transfer_t *transfer)
{
    CHECK(transfer && critical_depth==0 && mutex_depth<=1);
    submit_calls++;
    return submit_result;
}
static esp_err_t usb_host_endpoint_halt(void *dev_hdl, uint8_t ep_addr)
{ (void)dev_hdl;(void)ep_addr;CHECK(critical_depth==0);return ESP_OK; }
static esp_err_t usb_host_endpoint_flush(void *dev_hdl, uint8_t ep_addr)
{ (void)dev_hdl;(void)ep_addr;CHECK(critical_depth==0);return ESP_OK; }
static esp_err_t usb_host_endpoint_clear(void *dev_hdl, uint8_t ep_addr)
{ (void)dev_hdl;(void)ep_addr;CHECK(critical_depth==0);return ESP_OK; }
static void xSemaphoreTake(void *mutex, TickType_t timeout)
{ (void)mutex;(void)timeout; CHECK(mutex_depth==0);mutex_depth++; }
static void xSemaphoreGive(void *mutex)
{ (void)mutex;CHECK(mutex_depth==1);mutex_depth--; }
static size_t _ring_buffer_get_len(fake_ring_t *ring) { return ring->length; }
static esp_err_t _ring_buffer_push(fake_ring_t *ring, uint8_t *bytes, size_t count, TickType_t timeout)
{
    (void)timeout;
    CHECK(count<=sizeof(ring->data)-ring->length);
    memcpy(ring->data+ring->length,bytes,count);
    ring->length+=count;
    return ESP_OK;
}
static esp_err_t _ring_buffer_pop(fake_ring_t *ring, uint8_t *bytes, size_t count, size_t *got, TickType_t timeout)
{
    (void)timeout;
    CHECK(count<=ring->length);
    memcpy(bytes,ring->data,count);
    if (corrupt_pop_left && count>=2) {
        bytes[0]=0xa0;bytes[1]=0x0f; /* 4000: corrupt the real transfer, not the source ring. */
    }
    memmove(ring->data,ring->data+count,ring->length-count);
    ring->length-=count;
    *got=count;
    return ESP_OK;
}
static void uac_host_user_interface_callback(uac_iface_t *iface, int event)
{ (void)iface;CHECK(event>=0 && event<3);CHECK(mutex_depth==0 && critical_depth==0);notifications[event]++; }
static bool is_interface_in_list(uac_iface_t *iface) { return iface!=NULL; }
static esp_err_t uac_cs_request_set(uac_device_t *device,uac_cs_request_t *request)
{ (void)device;(void)request;return ESP_OK; }
static esp_err_t uac_cs_request_set_ep_frequency(uac_iface_t *iface,uint8_t endpoint,uint32_t rate)
{ (void)iface;(void)endpoint;(void)rate;return ESP_OK; }

/* Unarmed capture hooks only. Actual capture execution/races are covered by
 * tools/test_txpcm.py; these legacy gates retain their packet/history focus. */
uint32_t usbh_txpcm_new_epoch(void) { return 1; }
void usbh_txpcm_stream_end(const void *owner,uint32_t epoch) { (void)owner;(void)epoch; }
usbh_txpcm_token_t usbh_txpcm_before_submit(const void *owner,uint32_t epoch,const void *transfer,
    uint32_t rate,uint16_t format,uint8_t bits,uint8_t channels,uint8_t subframe,uint8_t address,uint8_t interface_number)
{ (void)owner;(void)epoch;(void)transfer;(void)rate;(void)format;(void)bits;(void)channels;(void)subframe;(void)address;(void)interface_number;return (usbh_txpcm_token_t){0}; }
void usbh_txpcm_submit_result(usbh_txpcm_token_t token,int result) { (void)token;(void)result; }
void usbh_txpcm_complete(const void *owner,uint32_t epoch,const void *transfer) { (void)owner;(void)epoch;(void)transfer; }
#include "uac_stream_functions.inc"

static fake_ring_t ring;
static uac_iface_t iface;
static usb_transfer_t transfer;
static usb_transfer_t *active[3], *available[3];
static uac_iface_alt_t alt;
static uac_device_t device;
static void setup(unsigned packets, bool in)
{
    memset(&ring,0,sizeof(ring));
    memset(&iface,0,sizeof(iface));
    memset(&transfer,0,sizeof(transfer));
    memset(active,0,sizeof(active));memset(available,0,sizeof(available));
    memset(&alt,0,sizeof(alt));
    memset(notifications,0,sizeof(notifications));
    info_log[0]=error_log[0]='\0';
    iface.state=UAC_INTERFACE_STATE_ACTIVE;
    iface.xfer_num=3; iface.packet_num=packets;
    iface.packet_size=24;iface.packet_frame_size=4;iface.packet_time_base=8000;
    iface.ringbuf=&ring;iface.ringbuf_size=sizeof(ring.data);iface.ringbuf_threshold=1024;
    iface.xfer_list=active;iface.free_xfer_list=available;
    iface.parent=&device;iface.iface_alt=&alt;iface.dev_info.type=in ? UAC_STREAM_RX : UAC_STREAM_TX;
    alt.dev_alt_param=(uac_host_dev_alt_param_t){UAC_TYPE_I_PCM,2,2,16};
    alt.ep_addr=in ? 0x81 : 1;alt.ep_mps=28;
    transfer.context=&iface;transfer.bEndpointAddress=in ? 0x81 : 1;
    transfer.data_buffer_size=sizeof(transfer.data_buffer);
    transfer.num_isoc_packets=packets;active[0]=&transfer;
    submit_result=ESP_OK;submit_calls=critical_depth=mutex_depth=0;clock_ticks=10;
    corrupt_pop_left=false;
}

/* A bounded triangle has a 100/sample slope and <=200 second difference.
 * The right channel is deliberately discontinuous: DEVICE measures only left. */
static int16_t smooth_sample(unsigned frame)
{
    unsigned phase=frame%96;
    return (int16_t)(phase<24 ? (int)phase*100 : phase<72 ? (48-(int)phase)*100 : ((int)phase-96)*100);
}
static void queue_pcm(unsigned first,unsigned frames,unsigned channels)
{
    CHECK(frames*channels*2<=sizeof(ring.data));
    for(unsigned frame=0;frame<frames;frame++) {
        for(unsigned channel=0;channel<channels;channel++) {
            int16_t v=channel ? (frame%2 ? INT16_MIN : INT16_MAX) : smooth_sample(first+frame);
            size_t offset=(frame*channels+channel)*2;
            ring.data[offset]=(uint8_t)v;ring.data[offset+1]=(uint8_t)((uint16_t)v>>8);
        }
    }
    ring.length=frames*channels*2;
}
static void complete_then_submit(unsigned first,unsigned channels)
{
    queue_pcm(first,144,channels);
    transfer.actual_num_bytes=transfer.num_bytes;
    for(int i=0;i<transfer.num_isoc_packets;i++) {
        transfer.isoc_packet_desc[i].actual_num_bytes=transfer.isoc_packet_desc[i].num_bytes;
        transfer.isoc_packet_desc[i].status=USB_TRANSFER_STATUS_COMPLETED;
    }
    stream_tx_xfer_done(&transfer);
}

static void pcm_discontinuity(void)
{
    scenario="TX actual PCM discontinuity";
    setup(24,false);
    queue_pcm(0,144,2);stream_tx_xfer_submit(&transfer);
    complete_then_submit(144,2);
    CHECK(iface.stream_stats.errors==0 && iface.stream_stats.skipped==0);
    corrupt_pop_left=true;complete_then_submit(288,2);corrupt_pop_left=false;
    CHECK(iface.stream_stats.pcm_samples==432 && iface.stream_stats.pcm_jumps==3);
    CHECK(iface.stream_stats.pcm_peak==4000 && iface.stream_stats.pcm_step==4100);
    CHECK(transfer.data_buffer[0]==0xa0 && transfer.data_buffer[1]==0x0f);
    CHECK(iface.stream_stats.errors==0 && iface.stream_stats.skipped==0);
    clock_ticks+=5000;_uac_trace_stream_transfer(&transfer);
    CHECK(strstr(info_log,"PCM left 432 samples, peak 4000, step 4100, jumps 3"));
    printf("PASS actual submitted PCM detects 3 bends from one corrupted sample while ISOC reports zero errors\n");
}

static void pcm_continuity(unsigned channels,bool break_waveform)
{
    scenario=break_waveform ? "TX waveform discontinuity negative control" : "PCM continuity crosses five-second bin";
    setup(24,false);alt.dev_alt_param.channels=(uint8_t)channels;
    iface.packet_size=6*channels*2;iface.packet_frame_size=channels*2;
    queue_pcm(12,144,channels);stream_tx_xfer_submit(&transfer);
    _uac_trace_stream_transfer(&transfer);
    clock_ticks+=5000;
    _uac_trace_stream_transfer(&transfer);
    CHECK(iface.stream_stats.pcm_samples==0 && iface.stream_stats.pcm_jumps==0);
    /* Break at the URB and log boundary. A diagnostic that resets history
     * there misses/creates exactly the discontinuities being investigated. */
    corrupt_pop_left=break_waveform;complete_then_submit(156,channels);corrupt_pop_left=false;
    CHECK(iface.stream_stats.pcm_samples==144 && iface.stream_stats.pcm_jumps==0);
    CHECK(iface.stream_stats.pcm_peak==2400 && iface.stream_stats.pcm_step==100);
    complete_then_submit(300,channels);
    CHECK(iface.stream_stats.pcm_samples==288 && iface.stream_stats.pcm_jumps==0);
    CHECK(iface.stream_stats.pcm_peak==2400 && iface.stream_stats.pcm_step==100);
    printf("PASS %s PCM16 continuity across packets/URBs/bin (left-channel only)\n",channels==1 ? "mono" : "stereo");
}

static void pcm_formats_and_restart(void)
{
    scenario="unsupported PCM formats bypass diagnostics";
    for(unsigned variant=0;variant<6;variant++) {
        setup(24,false);
        if(variant==0)alt.dev_alt_param.bit_resolution=24;
        if(variant==1)alt.dev_alt_param.subframe_size=3;
        if(variant==2)alt.dev_alt_param.channels=3;
        if(variant==3)alt.dev_alt_param.format=3;
        if(variant==4)transfer.bEndpointAddress=0x81;
        if(variant==5)alt.dev_alt_param.channels=0;
        memset(transfer.data_buffer,0xa5,96);transfer.num_bytes=96;
        CHECK(_uac_submit_stream_transfer(&transfer)==ESP_OK);
        CHECK(iface.stream_stats.pcm_samples==0 && iface.stream_stats.pcm_jumps==0);
    }
    scenario="PCM bend threshold is strictly greater than 300";
    setup(24,false);alt.dev_alt_param.channels=1;
    const uint8_t threshold[]={0x2c,0x01,0x58,0x02,0x57,0x02}; /* 300,600,599: bends300,0,-301. */
    memcpy(transfer.data_buffer,threshold,sizeof(threshold));transfer.num_bytes=sizeof(threshold);
    CHECK(_uac_submit_stream_transfer(&transfer)==ESP_OK);
    CHECK(iface.stream_stats.pcm_samples==3 && iface.stream_stats.pcm_jumps==1);
    scenario="PCM16 full signed range and transfer byte limit";
    setup(24,false);alt.dev_alt_param.channels=1;
    const uint8_t extrema[]={0x00,0x80,0xff,0x7f};
    memcpy(transfer.data_buffer,extrema,sizeof(extrema));
    transfer.num_bytes=sizeof(extrema);transfer.actual_num_bytes=0;
    memset(transfer.data_buffer+sizeof(extrema),0xa5,100);
    CHECK(_uac_submit_stream_transfer(&transfer)==ESP_OK);
    CHECK(iface.stream_stats.pcm_samples==2 && iface.stream_stats.pcm_peak==32768 && iface.stream_stats.pcm_step==65535);
    CHECK(!memcmp(transfer.data_buffer,extrema,sizeof(extrema)) && transfer.data_buffer[4]==0xa5);

    scenario="real resume resets PCM history";
    iface.state=UAC_INTERFACE_STATE_READY;iface.xfer_num=1;
    available[0]=&transfer;active[0]=NULL;
    CHECK(iface.stream_stats.pcm_prev!=0);
    CHECK(uac_host_interface_resume(&iface)==ESP_OK);
    CHECK(iface.state==UAC_INTERFACE_STATE_ACTIVE && iface.stream_stats.pcm_samples==0);
    CHECK(iface.stream_stats.pcm_prev==0 && iface.stream_stats.pcm_prev2==0);
    CHECK(iface.stream_stats.pcm_jumps==0 && iface.stream_stats.pcm_peak==0);
    queue_pcm(0,144,1);iface.packet_size=12;iface.packet_frame_size=2;
    stream_tx_xfer_submit(&transfer);
    CHECK(iface.stream_stats.pcm_samples==144 && iface.stream_stats.pcm_jumps==0);
    printf("PASS PCM format guards, signed bounds, unchanged payload and actual resume reset\n");
}

static void receive(bool with_errors, unsigned packets)
{
    scenario=with_errors ? "RX packet statuses" : "RX short packet layout";
    setup(packets,true);
    uint8_t expected[4096];size_t wanted=0;
    for (unsigned i=0;i<packets;i++) {
        usb_isoc_packet_desc_t *packet=&transfer.isoc_packet_desc[i];
        packet->num_bytes=28;
        packet->actual_num_bytes=(int[]){20,24,28,0}[i%4];
        packet->status=with_errors && i==7 ? USB_TRANSFER_STATUS_SKIPPED :
                       with_errors && i==9 ? USB_TRANSFER_STATUS_ERROR : USB_TRANSFER_STATUS_COMPLETED;
        memset(transfer.data_buffer+28*i,0xa5,28);
        for (int b=0;b<packet->actual_num_bytes;b++)
            transfer.data_buffer[28*i+b]=(uint8_t)(i*31+b);
        transfer.actual_num_bytes+=packet->actual_num_bytes;
        if (packet->status==USB_TRANSFER_STATUS_COMPLETED) {
            memcpy(expected+wanted,transfer.data_buffer+28*i,(size_t)packet->actual_num_bytes);
            wanted+=(size_t)packet->actual_num_bytes;
        }
    }
    stream_rx_xfer_done(&transfer);
    CHECK(submit_calls==1 && ring.length==wanted);
    CHECK(memcmp(expected,ring.data,wanted)==0);
    CHECK(iface.stream_stats.urbs==1 && iface.stream_stats.packets==packets && iface.stream_stats.bytes==wanted);
    CHECK(iface.stream_stats.skipped==(with_errors ? 1U : 0U));
    CHECK(iface.stream_stats.errors==(with_errors ? 1U : 0U));
    CHECK(iface.stream_stats.empty==packets/4-(with_errors ? 1U : 0U));
    CHECK(critical_depth==0 && mutex_depth==0);
    printf("PASS %s: %u packets, %zu exact PCM bytes\n",scenario,packets,wanted);
}

static void receive_mps196(void)
{
    scenario="RX requested196 actual192/188/196 layout";
    setup(3,true);
    const int actual[3]={192,188,196};
    uint8_t expected[576];size_t wanted=0;
    memset(transfer.data_buffer,0xa5,sizeof(transfer.data_buffer));
    for(unsigned i=0;i<3;i++) {
        transfer.isoc_packet_desc[i]=(usb_isoc_packet_desc_t){196,actual[i],USB_TRANSFER_STATUS_COMPLETED};
        /* The actual HCD creates independent qTD buffer pointers at the sum
         * of REQUESTED sizes: 0,196,392, even when DMA writes fewer bytes. */
        for(int b=0;b<actual[i];b++)transfer.data_buffer[196*i+b]=(uint8_t)(i*71+b);
        memcpy(expected+wanted,transfer.data_buffer+196*i,(size_t)actual[i]);
        wanted+=(size_t)actual[i];transfer.actual_num_bytes+=actual[i];
    }
    stream_rx_xfer_done(&transfer);
    CHECK(wanted==sizeof(expected) && ring.length==wanted);
    CHECK(!memcmp(ring.data,expected,wanted));
    CHECK(iface.stream_stats.bytes==wanted && iface.stream_stats.skipped==0 && iface.stream_stats.errors==0);
    printf("PASS actual RX requested196 slots exclude short-packet padding:192+188+196 exact bytes\n");
}

int main(int argc,char **argv)
{
    if(argc>1 && !strcmp(argv[1],"broken-waveform")) {
        pcm_continuity(2,true);
        return 0;
    }
    pcm_discontinuity();pcm_continuity(1,false);pcm_continuity(2,false);pcm_formats_and_restart();
    receive_mps196();receive(false,3);receive(false,24);receive(true,24);
    scenario="TX completed URB with skipped packet";
    setup(24,false);
    for (int i=0;i<576;i++)ring.data[i]=(uint8_t)(i*17);
    ring.length=576;
    transfer.num_bytes=576;transfer.actual_num_bytes=552;
    for(int i=0;i<24;i++)transfer.isoc_packet_desc[i]=(usb_isoc_packet_desc_t){24,i==11 ? 0 : 24,
        i==11 ? USB_TRANSFER_STATUS_SKIPPED : USB_TRANSFER_STATUS_COMPLETED};
    stream_tx_xfer_done(&transfer);
    CHECK(submit_calls==1 && ring.length==0 && transfer.num_bytes==576);
    CHECK(iface.stream_stats.packets==24 && iface.stream_stats.skipped==1 && iface.stream_stats.bytes==552);
    for(int i=0;i<576;i++)CHECK(transfer.data_buffer[i]==(uint8_t)(i*17));

    scenario="submit failure is visible";
    submit_result=ESP_ERR_INVALID_STATE;
    CHECK(_uac_submit_stream_transfer(&transfer)==ESP_ERR_INVALID_STATE);
    /* OUT error reporting belongs to the full TX caller after its mutex exits. */
    CHECK(iface.stream_stats.submit_failed==1);
    CHECK(submit_calls==2);

    scenario="five-second packet diagnostics";
    clock_ticks+=5000;
    _uac_trace_stream_transfer(&transfer);
    CHECK(strstr(info_log,"48 packets") && strstr(info_log,"skipped 2") && strstr(info_log,"submit_failed 1"));
    CHECK(strstr(info_log,"max_gap 5000 ms"));
    CHECK(iface.stream_stats.urbs==0 && iface.stream_stats.submit_failed==0);

    scenario="stopped callbacks cannot resubmit";
    setup(24,true);iface.state=UAC_INTERFACE_STATE_IDLE;
    stream_rx_xfer_done(&transfer);
    CHECK(submit_calls==0 && ring.length==0 && iface.stream_stats.urbs==0);
    setup(24,false);iface.state=UAC_INTERFACE_STATE_IDLE;
    stream_tx_xfer_done(&transfer);
    CHECK(submit_calls==0 && iface.stream_stats.urbs==0);

    scenario="TX starvation returns URB without advancing fractional phase";
    setup(24,false);iface.packet_size_frac=4100;iface.packet_frac_accum=123;
    stream_tx_xfer_submit(&transfer);
    CHECK(submit_calls==0 && iface.packet_frac_accum==123 && active[0]==NULL && available[0]==&transfer);
    CHECK(critical_depth==0 && mutex_depth==0);
    printf("PASS actual UAC stream completion, short-packet PCM and diagnostics (%u checks)\n",checks);
    return 0;
}
