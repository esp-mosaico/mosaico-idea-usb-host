// SPDX-License-Identifier: Apache-2.0
// Exercise real descriptor/update/lifecycle functions and real UI text paths.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app_draw.h"

static unsigned checks, locks, closes, detach_calls;
static const char *scenario;
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr,"FAIL %s line %d: %s\n",scenario,__LINE__,#x);exit(1); } } while (0)
typedef void *usb_device_handle_t;
typedef int esp_err_t;
enum { ESP_OK, USB_SPEED_LOW=0, USB_SPEED_FULL=1, USB_SPEED_HIGH=2 };
enum { USB_B_DESCRIPTOR_TYPE_INTERFACE=4, USB_B_DESCRIPTOR_TYPE_ENDPOINT=5 };
#define POWER_BUDGET_MA 500
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
typedef struct __attribute__((packed)) {
    uint8_t bLength,bDescriptorType;
    uint16_t wTotalLength;
    uint8_t bNumInterfaces,bConfigurationValue,iConfiguration,bmAttributes,bMaxPower;
} usb_config_desc_t;
typedef struct __attribute__((packed)) { uint8_t bLength,bDescriptorType;uint16_t words[]; } usb_str_desc_t;
typedef struct { uint16_t idVendor,idProduct,bcdUSB; } usb_device_desc_t;
typedef struct {
    unsigned speed;
    struct { void *dev_hdl;unsigned port_num; } parent;
    usb_str_desc_t *str_desc_product,*str_desc_manufacturer;
} usb_device_info_t;

#include "composite_state.inc"
static struct {
    slot_t dev[APP_DEVS];
    void *client;
    uint32_t seq;
    uint16_t gen;
    policy_t pol;
    uint8_t fs_tries;
    bool fs_failed;
} s;
static uint8_t configuration[256];
static usb_device_desc_t descriptor={0x303a,0x2986,0x0200};
static usb_device_handle_t next_handle;
static void usbh_lock(void) { locks++; }
static void usbh_unlock(void) { CHECK(locks);locks--; }
static esp_err_t usb_host_device_open(void *client,uint8_t addr,usb_device_handle_t *out)
{ (void)client;(void)addr;*out=next_handle;return ESP_OK; }
static esp_err_t usb_host_device_close(void *client,usb_device_handle_t handle)
{ (void)client;CHECK(handle);closes++;return ESP_OK; }
static esp_err_t usb_host_device_info(usb_device_handle_t handle,usb_device_info_t *out)
{ CHECK(handle);*out=(usb_device_info_t){.speed=USB_SPEED_HIGH};return ESP_OK; }
static esp_err_t usb_host_get_device_descriptor(usb_device_handle_t handle,const usb_device_desc_t **out)
{ CHECK(handle);*out=&descriptor;return ESP_OK; }
static esp_err_t usb_host_get_active_config_descriptor(usb_device_handle_t handle,const usb_config_desc_t **out)
{ CHECK(handle);*out=(void *)configuration;return ESP_OK; }
static bool usbh_xinput_attach(void *client,void *handle,uint8_t addr,const void *dd,const void *cfg)
{ (void)client;(void)handle;(void)addr;(void)dd;(void)cfg;return false; }
static bool usbh_midi_attach(void *client,void *handle,uint8_t addr,const void *cfg)
{ (void)client;(void)handle;(void)addr;(void)cfg;return false; }
static void begin_fs_switch(void) { CHECK(false); }
static void usbh_xinput_detach(uint8_t addr) { CHECK(addr);detach_calls++; }
static void usbh_midi_detach(uint8_t addr) { CHECK(addr);detach_calls++; }
static void usbh_uvc_gone(uint8_t addr) { CHECK(addr);detach_calls++; }
static void usbh_uac_gone(uint8_t addr) { CHECK(addr);detach_calls++; }
static void usbh_msc_gone(uint8_t addr) { CHECK(addr);detach_calls++; }
static bool usbh_xinput_finish(uint8_t addr) { CHECK(addr);return true; }
static bool usbh_midi_finish(uint8_t addr) { CHECK(addr);return true; }

#include "composite_core_functions.inc"

// The renderer is real; capture its text draw parameters rather than duplicate
// its READY/reason selection. Existing bilingual strings come from production.
static char drawn[64][160];
static unsigned drawn_count;
const app_info_t k_apps[AP__COUNT]={0};
void pg_text(pg_t *g,int x,int y,int w,int h,const prun_t *runs,int n,palign_t align)
{
    (void)g;(void)x;(void)y;(void)w;(void)h;(void)align;
    for(int i=0;i<n;i++)if(runs[i].s) {
        CHECK(drawn_count<64);
        snprintf(drawn[drawn_count++],160,"%s",runs[i].s);
    }
}
float pg_runs_width(const prun_t *runs,int n) { (void)runs;(void)n;return 0; }
void pg_rrect(pg_t *g,int x,int y,int w,int h,float r,uint32_t fill,uint32_t stroke,float sw)
{ (void)g;(void)x;(void)y;(void)w;(void)h;(void)r;(void)fill;(void)stroke;(void)sw; }
void pg_fill(pg_t *g,int x,int y,int w,int h,uint32_t color)
{ (void)g;(void)x;(void)y;(void)w;(void)h;(void)color; }
void pg_capsule(pg_t *g,float x0,float y0,float x1,float y1,float hw,uint32_t color)
{ (void)g;(void)x0;(void)y0;(void)x1;(void)y1;(void)hw;(void)color; }
void pg_matrix(pg_t *g,app_glyph_id_t glyph,int x,int y,int pitch,int cell,uint32_t on,uint32_t accent,uint32_t off,bool tile)
{ (void)g;(void)glyph;(void)x;(void)y;(void)pitch;(void)cell;(void)on;(void)accent;(void)off;(void)tile; }
int pg_matrix_size(app_glyph_id_t glyph,int pitch,int cell,bool tile)
{ (void)glyph;(void)cell;(void)tile;return pitch*7; }
void app_icon(pg_t *g,const char *name,int x,int y,int size,uint32_t rgb)
{ (void)g;(void)name;(void)x;(void)y;(void)size;(void)rgb; }
static app_ui_t app;
#include "composite_ui_functions.inc"

static bool has_text(const char *text)
{
    for(unsigned i=0;i<drawn_count;i++)if(!strcmp(drawn[i],text))return true;
    return false;
}
static void ui_checks(const app_dev_t *device,bool expected_limit)
{
    for(unsigned lang=0;lang<2;lang++) {
        memset(&app,0,sizeof(app));app.lang=lang;app.snap.ndev=1;app.snap.dev[0]=*device;
        app.cat=CAT_AUDIO;app.card_kind=device->kind;app.card_addr=device->addr;
        pg_t canvas={0};ui_t ui={.a=&app,.g=&canvas};
        const cat_info_t category={.kind=device->kind};
        const char *reason=ps_get((app_lang_t)lang,PS_REASON_UAC2);
        scenario="UI Home limitation";drawn_count=0;port_card(&ui);
        CHECK(has_text(reason)==expected_limit);
        scenario="UI device card limitation";drawn_count=0;device_card(&ui,&category);
        CHECK(has_text(reason)==expected_limit);
        scenario="UI insert card limitation";drawn_count=0;draw_card(&ui);
        CHECK(has_text(reason)==expected_limit);
    }
}

enum { HAS_TOUCH=1,HAS_BOOT=2,HAS_VIDEO=4,HAS_AUDIO1=8,HAS_AUDIO2=16 };
static unsigned wire_length,iface_num;
static void append(const uint8_t *bytes,size_t count)
{ CHECK(wire_length+count<=sizeof(configuration));memcpy(configuration+wire_length,bytes,count);wire_length+=(unsigned)count; }
static void interface(unsigned cls,unsigned sub,unsigned proto,unsigned alt)
{
    const uint8_t bytes[]={9,4,(uint8_t)iface_num++,(uint8_t)alt,0,(uint8_t)cls,(uint8_t)sub,(uint8_t)proto,0};
    append(bytes,sizeof(bytes));
}
static void make_configuration(unsigned features)
{
    memset(configuration,0,sizeof(configuration));wire_length=9;iface_num=0;
    if(features&(HAS_AUDIO1|HAS_AUDIO2)) {
        unsigned protocol=(features&HAS_AUDIO2) ? 0x20 : 0;
        interface(UC_AUDIO,1,protocol,0);interface(UC_AUDIO,2,protocol,1);
        const uint8_t endpoints[]={7,5,1,1,28,0,1, 7,5,0x81,1,28,0,1};
        append(endpoints,sizeof(endpoints));
    }
    if(features&HAS_TOUCH)interface(UC_HID,0,0,0);
    if(features&HAS_BOOT)interface(UC_HID,1,1,0);
    if(features&HAS_VIDEO)interface(UC_VIDEO,2,0,0);
    usb_config_desc_t *cfg=(void *)configuration;
    *cfg=(usb_config_desc_t){9,2,(uint16_t)wire_length,(uint8_t)iface_num,1,0,0,50};
}
static slot_t *connect(unsigned features)
{
    memset(&s,0,sizeof(s));closes=detach_calls=0;locks=0;
    make_configuration(features);next_handle=(void *)(uintptr_t)0x1000;
    on_new(7);
    slot_t *slot=slot_of(7);CHECK(slot && locks==0);
    return slot;
}

static unsigned permutations;
static void composite_order(unsigned features,const unsigned *order,unsigned count)
{
    scenario="composite config reason";
    slot_t *slot=connect(features);
    CHECK(slot->config_reason==PDR_UAC2 && slot->d.reason==PDR_UAC2);
    CHECK((slot->d.caps&(PCAP_MIC|PCAP_SPK))==(PCAP_MIC|PCAP_SPK));
    uint32_t advertised=slot->d.caps;
    for(unsigned i=0;i<count;i++) {
        if(order[i]==0 || order[i]==3)usbh_dev_update(7,0,PDS_UNSUPPORTED,PDR_UAC2);
        else if(order[i]==1)usbh_dev_update(7,(features&HAS_BOOT) ? PCAP_KEYS : PCAP_TOUCH,PDS_READY,PDR_NONE);
        else usbh_dev_update(7,PCAP_CAM,PDS_READY,PDR_NONE);
    }
    scenario="composite READY retains UAC2 reason";
    CHECK(slot->d.reason==PDR_UAC2);
    scenario="callback order retains usable function";
    CHECK(slot->d.status==PDS_READY);
    CHECK((slot->d.caps&advertised)==advertised);
    CHECK((slot->d.caps&(PCAP_MIC|PCAP_SPK))==(PCAP_MIC|PCAP_SPK));
    if(features&HAS_VIDEO)CHECK(slot->d.kind==PK_CAMERA && (slot->d.caps&PCAP_CAM));
    ui_checks(&slot->d,true);
    permutations++;
}
static void permute(unsigned features,unsigned *events,unsigned count,unsigned at)
{
    if(at==count) { composite_order(features,events,count);return; }
    for(unsigned i=at;i<count;i++) {
        unsigned tmp=events[at];events[at]=events[i];events[i]=tmp;
        permute(features,events,count,at+1);
        tmp=events[at];events[at]=events[i];events[i]=tmp;
    }
}

int main(void)
{
    unsigned hid_events[]={0,3,1},video_events[]={0,3,2},all_events[]={0,3,1,2};
    permute(HAS_AUDIO2|HAS_TOUCH,hid_events,3,0);
    permute(HAS_AUDIO2|HAS_BOOT,hid_events,3,0);
    permute(HAS_AUDIO2|HAS_VIDEO,video_events,3,0);
    permute(HAS_AUDIO2|HAS_TOUCH|HAS_VIDEO,all_events,4,0);

    scenario="pure UAC2 remains unsupported";
    slot_t *slot=connect(HAS_AUDIO2);
    usbh_dev_update(7,0,PDS_UNSUPPORTED,PDR_UAC2);
    CHECK(slot->d.status==PDS_UNSUPPORTED && slot->d.reason==PDR_UAC2);

    const unsigned normal[]={HAS_AUDIO1,HAS_VIDEO,HAS_BOOT,HAS_TOUCH};
    const uint32_t ready_caps[]={PCAP_MIC|PCAP_SPK,PCAP_CAM,PCAP_KEYS,PCAP_TOUCH};
    for(unsigned i=0;i<4;i++) {
        scenario="ordinary device has no new limitation";slot=connect(normal[i]);
        CHECK(slot->config_reason==PDR_NONE && slot->d.reason==PDR_NONE);
        usbh_dev_update(7,ready_caps[i],PDS_READY,PDR_NONE);
        CHECK(slot->d.status==PDS_READY && slot->d.reason==PDR_NONE);
        ui_checks(&slot->d,false);
        scenario="dynamic errors retain original recovery semantics";
        usbh_dev_update(7,0,PDS_ERROR,PDR_DRIVER);CHECK(slot->d.status==PDS_ERROR && slot->d.reason==PDR_DRIVER);
        usbh_dev_update(7,0,PDS_STARTING,PDR_NONE);CHECK(slot->d.status==PDS_STARTING && slot->d.reason==PDR_DRIVER);
        usbh_dev_update(7,ready_caps[i],PDS_READY,PDR_NONE);CHECK(slot->d.status==PDS_READY && slot->d.reason==PDR_NONE);
    }
    scenario="dynamic error takes precedence over configuration limitation";
    slot=connect(HAS_AUDIO2|HAS_TOUCH);usbh_dev_update(7,PCAP_TOUCH,PDS_READY,PDR_NONE);
    usbh_dev_update(7,0,PDS_ERROR,PDR_DRIVER);CHECK(slot->d.reason==PDR_DRIVER && slot->d.status==PDS_ERROR);
    usbh_dev_update(7,PCAP_TOUCH,PDS_READY,PDR_NONE);CHECK(slot->d.reason==PDR_UAC2 && slot->d.status==PDS_READY);

    scenario="detach and reused slot clear configuration limitation";
    usb_device_handle_t old=slot->h;on_gone(old);CHECK(slot->closing && !slot_of(7));
    unsigned gen=s.gen;usbh_dev_update(7,PCAP_TOUCH,PDS_READY,PDR_NONE);CHECK(s.gen==gen);
    reap_closing();CHECK(!slot->used && closes==1 && detach_calls==5);
    make_configuration(HAS_VIDEO);next_handle=(void *)(uintptr_t)0x2000;on_new(7);
    slot=slot_of(7);CHECK(slot && slot->h!=old && slot->config_reason==PDR_NONE && slot->d.reason==PDR_NONE);
    CHECK(!(slot->d.caps&(PCAP_MIC|PCAP_SPK|PCAP_TOUCH)));
    usbh_dev_update(7,PCAP_CAM,PDS_READY,PDR_NONE);ui_checks(&slot->d,false);
    CHECK(locks==0);
    printf("PASS actual composite scan/update/attach/detach and bilingual UI (%u callback permutations, %u checks)\n",permutations,checks);
    return 0;
}
