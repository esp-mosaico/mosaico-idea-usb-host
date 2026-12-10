// SPDX-License-Identifier: Apache-2.0
// Runs the actual dependency start and TX-fill functions with a fake USB link.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NOT_FOUND,
       ESP_ERR_INVALID_SIZE, ESP_ERR_NOT_SUPPORTED, ESP_ERR_TIMEOUT };
enum { USB_SPEED_LOW, USB_SPEED_FULL, USB_SPEED_HIGH };
enum { UAC_INTERFACE_STATE_IDLE, UAC_INTERFACE_STATE_READY, UAC_INTERFACE_STATE_ACTIVE };
#define CONFIG_UAC_NUM_ISOC_URBS 3
#define CONFIG_UAC_NUM_PACKETS_PER_URB 3
#define DEFAULT_CTRL_XFER_TIMEOUT_MS 100
#define FLAG_STREAM_SUSPEND_AFTER_START 1
#define ESP_LOGD(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define UAC_RETURN_ON_FALSE(condition, error, message) do { if (!(condition)) return (error); } while (0)
#define UAC_RETURN_ON_INVALID_ARG(value) UAC_RETURN_ON_FALSE((value), ESP_ERR_INVALID_ARG, "")
#define UAC_RETURN_ON_ERROR(call, message) do { esp_err_t e_=(call); if(e_) return e_; } while (0)
#define UAC_GOTO_ON_ERROR(call, message) do { ret=(call); if(ret) goto fail; } while (0)
#define UAC_GOTO_ON_FALSE(condition, error, message) do { if (!(condition)) { ret=(error); goto fail; } } while (0)

typedef struct { int speed; } usb_device_info_t;
typedef struct { uint32_t unused; } uac_stream_stats_t;
typedef struct { void *dev_hdl; } uac_device_t;
typedef struct {
    uint8_t channels, bit_resolution, subframe_size, sample_freq_type;
    uint32_t sample_freq[4], sample_freq_lower, sample_freq_upper;
} uac_host_dev_alt_param_t;
typedef struct {
    uac_host_dev_alt_param_t dev_alt_param;
    uint32_t cur_sampling_freq;
    uint16_t ep_mps;
    uint8_t interval, ep_addr;
} uac_iface_alt_t;
typedef struct {
    uac_device_t *parent;
    uac_iface_alt_t *iface_alt;
    struct { uint8_t iface_alt_num; } dev_info;
    uint8_t cur_alt, state, xfer_num, packet_num;
    uint32_t flags, packet_frame_size, packet_size, packet_size_frac;
    uint32_t packet_frac_accum, packet_time_base;
    uac_stream_stats_t stream_stats;
} uac_iface_t;
typedef void *uac_host_device_handle_t;
typedef struct { uint8_t channels, bit_resolution; uint32_t sample_freq, flags; } uac_host_stream_config_t;
typedef struct {
    struct { uint32_t num_bytes; } isoc_packet_desc[64];
    uint32_t num_bytes;
} usb_transfer_t;

static int link_speed, information_error;
static unsigned locks, claims, resumes, frees, information_queries;
static unsigned checks;
static const char *scenario;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr,"FAIL %s line %d: %s\n",scenario,__LINE__,#x); exit(1); } } while (0)
static esp_err_t usb_host_device_info(void *handle, usb_device_info_t *out)
{
    (void)handle;
    information_queries++;
    if (information_error)
        return information_error;
    out->speed=link_speed;
    return ESP_OK;
}
static uac_iface_t *get_iface_by_handle(void *h) { return h; }
static esp_err_t uac_host_interface_try_lock(uac_iface_t *i, unsigned ms) { (void)i;(void)ms; locks++; return ESP_OK; }
static void uac_host_interface_unlock(uac_iface_t *i) { (void)i; locks--; }
static esp_err_t uac_host_interface_claim_and_prepare_transfer(uac_iface_t *i) { claims++; i->state=UAC_INTERFACE_STATE_READY;return ESP_OK; }
static esp_err_t uac_host_interface_resume(uac_iface_t *i) { resumes++; i->state=UAC_INTERFACE_STATE_ACTIVE;return ESP_OK; }
static void uac_host_interface_release_and_free_transfer(uac_iface_t *i) { (void)i; frees++; }

#include "uac_hs_functions.inc"

static uac_device_t device;
static uac_iface_alt_t alt;
static uac_iface_t iface;
static uac_host_stream_config_t config;
static void setup(int speed, uint8_t interval, uint32_t hz, uint8_t channels, uint8_t sample_bytes, uint16_t mps)
{
    memset(&iface,0,sizeof(iface));
    memset(&alt,0,sizeof(alt));
    alt.dev_alt_param=(uac_host_dev_alt_param_t){.channels=channels,.bit_resolution=sample_bytes*8,
        .subframe_size=sample_bytes,.sample_freq_type=1,.sample_freq={hz}};
    alt.interval=interval;
    alt.ep_mps=mps;
    iface.parent=&device; iface.iface_alt=&alt; iface.dev_info.iface_alt_num=1;
    config=(uac_host_stream_config_t){.channels=channels,.bit_resolution=sample_bytes*8,.sample_freq=hz};
    link_speed=speed; information_error=0;
    locks=claims=resumes=frees=information_queries=0;
}

static void stream(const char *name, int speed, uint8_t interval, uint32_t hz, uint8_t channels,
                   uint8_t sample_bytes, uint16_t mps, unsigned minimum, unsigned maximum,
                   unsigned transfers_in_three_seconds)
{
    scenario=name;
    setup(speed,interval,hz,channels,sample_bytes,mps);
    CHECK(uac_host_device_start(&iface,&config)==ESP_OK);
    CHECK(locks==0 && claims==1 && resumes==1 && frees==0);
    unsigned expected_packets=speed==USB_SPEED_HIGH ? (24U+(1U<<(interval-1))-1)/(1U<<(interval-1)) : 3;
    CHECK(iface.packet_num==expected_packets);
    uint64_t total=0;
    unsigned smallest=UINT32_MAX, largest=0;
    for (unsigned n=0;n<transfers_in_three_seconds;n++) {
        usb_transfer_t transfer;
        memset(&transfer,0xa5,sizeof(transfer));
        uint32_t bytes=_uac_fill_tx_xfer_packets(&iface,&transfer);
        unsigned local_total=0;
        for (unsigned k=0;k<iface.packet_num;k++) {
            unsigned count=transfer.isoc_packet_desc[k].num_bytes;
            CHECK(count%(channels*sample_bytes)==0 && count<=mps);
            if (count<smallest) smallest=count;
            if (count>largest) largest=count;
            local_total+=count;
        }
        CHECK(bytes==local_total && transfer.num_bytes==bytes);
        total+=bytes;
    }
    CHECK(smallest==minimum && largest==maximum);
    CHECK(total==(uint64_t)hz*3*channels*sample_bytes);
    CHECK(iface.packet_frac_accum==0);
    printf("PASS %s: packets %u..%u B, %llu B/3s\n",name,smallest,largest,(unsigned long long)total);
}

int main(void)
{
    scenario="USB information shim";
    usb_device_info_t info;
    CHECK(usb_host_device_info(NULL,&info)==ESP_OK);
    stream("FS 48k stereo16",USB_SPEED_FULL,1,48000,2,2,196,192,192,1000);
    stream("FS 44.1k stereo16",USB_SPEED_FULL,1,44100,2,2,180,176,180,1000);
    stream("HS 48k stereo16 125us",USB_SPEED_HIGH,1,48000,2,2,28,24,24,1000);
    stream("HS 44.1k stereo16 125us",USB_SPEED_HIGH,1,44100,2,2,28,20,24,1000);
    stream("HS 44.1k stereo16 250us",USB_SPEED_HIGH,2,44100,2,2,48,44,48,1000);
    stream("HS 44.1k stereo16 500us",USB_SPEED_HIGH,3,44100,2,2,92,88,92,1000);
    stream("HS 48k stereo16 1ms",USB_SPEED_HIGH,4,48000,2,2,196,192,192,1000);
    stream("HS 44.1k stereo16 1ms",USB_SPEED_HIGH,4,44100,2,2,180,176,180,1000);
    stream("HS 96k stereo24 125us",USB_SPEED_HIGH,1,96000,2,3,78,72,72,1000);
    stream("HS 11.025k mono16 125us",USB_SPEED_HIGH,1,11025,1,2,6,2,4,1000);
    for (uint8_t interval=1;interval<=6;interval++) {
        scenario="HS queue wall-clock budget";
        uint32_t ticks=1U<<(interval-1);
        setup(USB_SPEED_HIGH,interval,8000,1,2,(uint16_t)(2*ticks));
        CHECK(uac_host_device_start(&iface,&config)==ESP_OK);
        CHECK(iface.packet_num==((24U+ticks-1)/ticks));
        CHECK(iface.packet_num*ticks>=24U && iface.packet_num*ticks<=61U);
    }
    scenario="HS descriptor capacity rejection";
    setup(USB_SPEED_HIGH,7,8000,1,2,128);
    CHECK(uac_host_device_start(&iface,&config)==ESP_ERR_NOT_SUPPORTED && claims==0 && locks==0);
    for (int direction=0;direction<2;direction++) {
        scenario=direction ? "microphone capacity rejection" : "speaker capacity rejection";
        setup(USB_SPEED_HIGH,1,44100,2,2,20);
        alt.ep_addr=direction ? 0x81 : 1;
        CHECK(uac_host_device_start(&iface,&config)==ESP_ERR_INVALID_SIZE);
        CHECK(locks==0 && claims==0 && resumes==0 && frees==0);
    }
    scenario="HS interval capacity";
    setup(USB_SPEED_HIGH,4,48000,2,2,28);
    CHECK(uac_host_device_start(&iface,&config)==ESP_ERR_INVALID_SIZE && claims==0 && locks==0);
    for (int interval=0;interval<=17;interval+=17) {
        scenario="invalid HS interval";
        setup(USB_SPEED_HIGH,(uint8_t)interval,48000,2,2,28);
        CHECK(uac_host_device_start(&iface,&config)==ESP_ERR_INVALID_ARG && claims==0 && locks==0);
    }
    scenario="USB speed query error";
    setup(USB_SPEED_HIGH,1,48000,2,2,28); information_error=ESP_ERR_TIMEOUT;
    CHECK(uac_host_device_start(&iface,&config)==ESP_ERR_TIMEOUT && claims==0 && locks==0);
    scenario="low speed rejection";
    setup(USB_SPEED_LOW,1,48000,2,2,196);
    CHECK(uac_host_device_start(&iface,&config)==ESP_ERR_NOT_SUPPORTED && claims==0 && locks==0);
    scenario="overflow guard";
    setup(USB_SPEED_HIGH,16,UINT32_MAX,2,2,1024);
    CHECK(uac_host_device_start(&iface,&config)==ESP_ERR_INVALID_SIZE && claims==0 && locks==0);
    scenario="suspended start still prepares timing";
    setup(USB_SPEED_HIGH,1,48000,2,2,28); config.flags=FLAG_STREAM_SUSPEND_AFTER_START;
    CHECK(uac_host_device_start(&iface,&config)==ESP_OK && claims==1 && resumes==0 && locks==0);
    usb_transfer_t transfer;
    CHECK(_uac_fill_tx_xfer_packets(&iface,&transfer)==576);
    printf("PASS UAC actual start/TX interval timing (%u checks)\n",checks);
    return 0;
}
