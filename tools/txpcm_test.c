// SPDX-License-Identifier: Apache-2.0
// Actual capture module and actual generated submit/complete/suspend functions.
#include <assert.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "usb/usb_host.h"
#include "usbh_pcm_diag.h"
static atomic_llong time_us;
static atomic_bool paused,release_pause;
static _Thread_local int thread_kind;
static int pause_mode;
static unsigned checks,failures,submit_calls,refills,events;
static const char *scenario;
#define CHECK(c,...) do{checks++;if(!(c)){failures++;fprintf(stderr,"FAIL %s: ",scenario);fprintf(stderr,__VA_ARGS__);fputc('\n',stderr);}}while(0)
int64_t esp_timer_get_time(void){return atomic_fetch_add(&time_us,10);}
static void wait_for(atomic_bool *p)
{struct timespec begin,now;clock_gettime(CLOCK_MONOTONIC,&begin);while(!atomic_load(p)){sched_yield();clock_gettime(CLOCK_MONOTONIC,&now);if(now.tv_sec-begin.tv_sec>3)abort();}}
static void native_pause(unsigned mode)
{if(pause_mode==(int)mode&&thread_kind==(int)mode){atomic_store(&paused,true);wait_for(&release_pause);}}
#include "txpcm_module.inc"

typedef int esp_err_t;
typedef uint32_t TickType_t;
enum {ESP_OK,ESP_ERR_INVALID_STATE,ESP_ERR_INVALID_ARG,ESP_ERR_NOT_FOUND,ESP_ERR_NOT_FINISHED};
enum {UAC_INTERFACE_STATE_IDLE,UAC_INTERFACE_STATE_ACTIVE,UAC_INTERFACE_STATE_READY,UAC_INTERFACE_STATE_SUSPENDING};
enum {UAC_STREAM_RX,UAC_STREAM_TX,UAC_TYPE_I_PCM=1};
enum {UAC_HOST_DEVICE_EVENT_RX_DONE,UAC_HOST_DEVICE_EVENT_TX_DONE,UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR};
#define TAG "native"
#define portTICK_PERIOD_MS 1
#define portMAX_DELAY UINT_MAX
#define USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK 0x80
#define USB_B_ENDPOINT_ADDRESS_EP_NUM_MASK 0x0f
#define UAC_RETURN_ON_INVALID_ARG(p) do{if(!(p))return ESP_ERR_INVALID_ARG;}while(0)
#define UAC_RETURN_ON_FALSE(c,e,...) do{if(!(c))return(e);}while(0)
#define UAC_RETURN_ON_ERROR(c,...) do{int e=(c);if(e)return e;}while(0)
static pthread_mutex_t uac_mutex=PTHREAD_MUTEX_INITIALIZER;
#define UAC_ENTER_CRITICAL() pthread_mutex_lock(&uac_mutex)
#define UAC_EXIT_CRITICAL() pthread_mutex_unlock(&uac_mutex)
static void native_log(const char *tag,const char *fmt,...){(void)tag;(void)fmt;}
#define ESP_LOGI(...) native_log(__VA_ARGS__)
#define ESP_LOGW(...) native_log(__VA_ARGS__)
#define ESP_LOGE(...) native_log(__VA_ARGS__)
#include "txpcm_stats.inc"
typedef struct {uint16_t format;uint8_t channels,subframe_size,bit_resolution;}uac_host_dev_alt_param_t;
typedef struct {uac_host_dev_alt_param_t dev_alt_param;uint8_t ep_addr;uint16_t ep_mps;uint32_t cur_sampling_freq;}uac_iface_alt_t;
typedef struct {void *dev_hdl;uint8_t addr;}uac_device_t;
typedef struct {
 unsigned state;uint8_t cur_alt,xfer_num;uint32_t pcm_epoch;
 uac_device_t *parent;uac_iface_alt_t *iface_alt;uac_stream_stats_t stream_stats;
 struct{uint8_t iface_num,type;}dev_info;
 usb_transfer_t **xfer_list,**free_xfer_list;void *ringbuf,*ringbuf_mutex;
}uac_iface_t;
static int xSemaphoreTake(void *m,unsigned t){(void)m;(void)t;return 1;}
static void xSemaphoreGive(void *m){(void)m;}
static void stream_tx_xfer_done(usb_transfer_t *);
static void stream_tx_xfer_submit(usb_transfer_t *t){refills++;memset(t->data_buffer,0xce,(size_t)t->num_bytes);}
static TickType_t xTaskGetTickCount(void){return (TickType_t)(atomic_load(&time_us)/1000);}
static const char *esp_err_to_name(int e){return e?"error":"OK";}
static bool early_callback,fail_submit,block_submit;
static unsigned early_ready_observed;
static esp_err_t usb_host_transfer_submit(usb_transfer_t *t)
{
 submit_calls++;
 if(block_submit&&thread_kind==3){atomic_store(&paused,true);wait_for(&release_pause);}
 if(early_callback){
  t->status=USB_TRANSFER_STATUS_COMPLETED;stream_tx_xfer_done(t);
  if(s_pcm.meta.samples==TXPCM_SAMPLES&&atomic_load(&s_pcm_state)==P_READY){early_ready_observed++;CHECK(false,"early callback published before submit result");}
 }
 return fail_submit?ESP_ERR_INVALID_STATE:ESP_OK;
}
static void uac_host_user_interface_callback(uac_iface_t *i,int event){(void)i;(void)event;events++;}
typedef struct{uint8_t bytes[8];}usb_setup_packet_t;
typedef usb_setup_packet_t uac_cs_request_t;
#define USB_SETUP_PACKET_INIT_SET_INTERFACE(p,i,a) memset((p),0,sizeof(*(p)))
static bool is_interface_in_list(uac_iface_t *i){return i!=NULL;}
static int uac_cs_request_set(void *p,void *r){(void)p;(void)r;return 0;}
static int usb_host_endpoint_halt(void *h,unsigned ep){(void)h;(void)ep;return 0;}
static int usb_host_endpoint_flush(void *h,unsigned ep){(void)h;(void)ep;return 0;}
static int usb_host_endpoint_clear(void *h,unsigned ep){(void)h;(void)ep;return 0;}
static void _ring_buffer_flush(void *p){(void)p;}
#include "txpcm_functions.inc"

static usb_transfer_t transfers[20];static uint8_t bytes[20][576];
static usb_transfer_t *active[3],*available[3];
static uac_iface_t iface;static uac_device_t parent;static uac_iface_alt_t alt;
static int command(const char *text,char *out){memset(out,0,1024);return usbh_txpcm_command(text,out,1024);}
static unsigned le32(const uint8_t *p){return p[0]|(unsigned)p[1]<<8|(unsigned)p[2]<<16|(unsigned)p[3]<<24;}
static void reset(void)
{
 memset(&s_pcm,0,sizeof(s_pcm));atomic_store(&s_pcm_state,P_IDLE);atomic_store(&s_pcm_seq,0);atomic_store(&s_pcm_epochs,0);
 memset(&iface,0,sizeof(iface));memset(&alt,0,sizeof(alt));memset(&parent,0,sizeof(parent));memset(transfers,0,sizeof(transfers));
 atomic_store(&time_us,1000000);atomic_store(&paused,false);atomic_store(&release_pause,false);pause_mode=0;
 early_callback=fail_submit=block_submit=false;thread_kind=0;submit_calls=refills=events=early_ready_observed=0;
 iface.state=UAC_INTERFACE_STATE_ACTIVE;iface.pcm_epoch=usbh_txpcm_new_epoch();iface.parent=&parent;iface.iface_alt=&alt;
 iface.dev_info.type=UAC_STREAM_TX;iface.dev_info.iface_num=1;iface.xfer_num=3;iface.xfer_list=active;iface.free_xfer_list=available;iface.ringbuf=(void*)1;
 alt.dev_alt_param=(uac_host_dev_alt_param_t){.format=1,.channels=2,.subframe_size=2,.bit_resolution=16};alt.ep_addr=1;alt.ep_mps=196;alt.cur_sampling_freq=48000;
 for(unsigned i=0;i<20;i++){transfers[i].data_buffer=bytes[i];transfers[i].data_buffer_size=576;transfers[i].context=&iface;transfers[i].bEndpointAddress=1;}
 for(unsigned i=0;i<3;i++)active[i]=available[i]=&transfers[i];
}
static void fill(unsigned index,unsigned base,bool hs4)
{
 usb_transfer_t *t=&transfers[index];t->num_bytes=576;t->num_isoc_packets=hs4?3:24;t->status=USB_TRANSFER_STATUS_COMPLETED;
 for(int i=0;i<t->num_isoc_packets;i++)t->isoc_packet_desc[i]=(usb_isoc_packet_desc_t){hs4?192:24,hs4?192:24,USB_TRANSFER_STATUS_COMPLETED};
 for(unsigned i=0;i<144;i++){int16_t left=(int16_t)(base+i+1),right=(int16_t)(-left-1);t->data_buffer[4*i]=(uint8_t)left;t->data_buffer[4*i+1]=(uint8_t)((uint16_t)left>>8);t->data_buffer[4*i+2]=(uint8_t)right;t->data_buffer[4*i+3]=(uint8_t)((uint16_t)right>>8);}
}
static void arm(void){char out[1024];int n=command("txpcm_arm",out);CHECK(n>0&&strstr(out,"\"ok\":true"),"arm failed: %s",out);}
static void submit_done(unsigned index){CHECK(_uac_submit_stream_transfer(&transfers[index])==ESP_OK,"actual submit changed return");stream_tx_xfer_done(&transfers[index]);}
static void invalid(const char *reason)
{char out[1024];int n=command("txpcm_info",out);CHECK(n>0&&strstr(out,"\"valid\":false")&&strstr(out,reason),"invalid condition not published (%s): %s",reason,out);}
static void populate(bool hs4,unsigned count)
{for(unsigned i=0;i<count;i++){fill(i%3,i*144,hs4);submit_done(i%3);}}
static void exact_roundtrip(bool hs4)
{
 scenario=hs4?"actual HS1ms left PCM before refill":"actual HS125us left PCM before refill";reset();fill(0,0,hs4);
 uint8_t original[576];memcpy(original,bytes[0],576);CHECK(_uac_submit_stream_transfer(&transfers[0])==ESP_OK,"unarmed submit failed");CHECK(!memcmp(original,bytes[0],576)&&atomic_load(&s_pcm_state)==P_IDLE,"unarmed capture changed payload or state");
 arm();populate(hs4,29);CHECK(atomic_load(&s_pcm_state)==P_READY&&!s_pcm.meta.reason&&s_pcm.meta.samples==4096,"valid4096 not published");CHECK(s_pcm.meta.urbs==29&&s_pcm.meta.first_ticket==1&&s_pcm.meta.last_ticket==29,"ticket range/last partial URB wrong");
 char out[1024],text[64];uint8_t recovered[8192];unsigned seq=s_pcm.meta.seq;
 for(unsigned offset=0;offset<8192;){unsigned n=8192-offset;if(n>480)n=480;snprintf(text,sizeof(text),"txpcm_read %u %u %u",seq,offset,n);int got=command(text,out);CHECK(got==(int)(32+n)&&got<=512&&!memcmp(out,"TXP1",4),"bounded header/length");CHECK(le32((uint8_t*)out+4)==seq&&le32((uint8_t*)out+8)==iface.pcm_epoch&&le32((uint8_t*)out+12)==48000&&le32((uint8_t*)out+16)==4096&&le32((uint8_t*)out+20)==offset&&le32((uint8_t*)out+24)==n&&le32((uint8_t*)out+28)==1,"self-describing header");memcpy(recovered+offset,out+32,n);offset+=n;}
 for(unsigned i=0;i<4096;i++)CHECK((int16_t)(recovered[2*i]|(unsigned)recovered[2*i+1]<<8)==(int16_t)(i+1),"completed PCM differs from LEFT before refill at sample%u",i);
 usbh_txpcm_stream_end(&iface,iface.pcm_epoch);command("txpcm_info",out);CHECK(strstr(out,"\"valid\":true"),"stopping source invalidated immutable ready data");
 s_pcm.meta.armed_us=s_pcm.meta.first_us=s_pcm.meta.last_us=s_pcm.meta.done_us=INT64_MAX;s_pcm.meta.seq=s_pcm.meta.epoch=s_pcm.meta.first_ticket=s_pcm.meta.last_ticket=s_pcm.meta.urbs=UINT32_MAX;
 for(unsigned i=0;i<8;i++)s_pcm.meta.errors[i]=UINT32_MAX;CHECK(command("txpcm_info",out)>0,"max-width metadata did not fit512B");
}
static void failures_and_epochs(void)
{
 scenario="submit,packet,format,epoch failures never synthesize valid window";
 for(int mode=0;mode<11;mode++){
  reset();arm();fill(0,0,false);
  if(mode==0){fail_submit=true;_uac_submit_stream_transfer(&transfers[0]);invalid("submit");continue;}
  if(mode==6)alt.dev_alt_param.bit_resolution=24;
  if(mode==7)alt.cur_sampling_freq=44100;
  if(mode==8)alt.dev_alt_param.channels=1;
  _uac_submit_stream_transfer(&transfers[0]);
  if(mode>=6&&mode<=8){invalid("format");continue;}
  if(mode==1)transfers[0].isoc_packet_desc[1].status=USB_TRANSFER_STATUS_SKIPPED;
  if(mode==2)transfers[0].isoc_packet_desc[1].status=USB_TRANSFER_STATUS_ERROR;
  if(mode==3)transfers[0].isoc_packet_desc[1].actual_num_bytes=0;
  if(mode==4)transfers[0].isoc_packet_desc[1].actual_num_bytes=20;
  if(mode==5)transfers[0].status=USB_TRANSFER_STATUS_NO_DEVICE;
  if(mode==9)iface.pcm_epoch++;
  if(mode==10)transfers[0].num_bytes=572;
  stream_tx_xfer_done(&transfers[0]);invalid(mode==9?"epoch":mode==10?"length":mode==5?"transfer":mode<=2?"packet":"short");
 }
 reset();arm();populate(false,1);CHECK(uac_host_interface_suspend(&iface)==ESP_OK,"actual suspend failed");invalid("epoch");
 iface.state=UAC_INTERFACE_STATE_ACTIVE;iface.pcm_epoch=usbh_txpcm_new_epoch();arm();populate(true,29);CHECK(s_pcm.meta.samples==4096&&!s_pcm.meta.reason,"reopen did not create fresh valid capture");
 reset();arm();fill(0,0,false);fill(1,144,false);_uac_submit_stream_transfer(&transfers[0]);_uac_submit_stream_transfer(&transfers[1]);stream_tx_xfer_done(&transfers[1]);invalid("order");
 reset();arm();populate(false,1);fill(1,144,false);stream_tx_xfer_done(&transfers[1]);invalid("untracked");
 reset();arm();for(unsigned i=0;i<17;i++){fill(i,i*144,false);_uac_submit_stream_transfer(&transfers[i]);}invalid("overflow");
}
static void early(void)
{
 scenario="callback before submit return waits for known result";
 for(int fail=0;fail<2;fail++){
  reset();arm();populate(false,28);fill(0,4032,false);early_callback=true;fail_submit=fail;
  int ret=_uac_submit_stream_transfer(&transfers[0]);CHECK(ret==(fail?ESP_ERR_INVALID_STATE:ESP_OK),"submit result changed");CHECK(!early_ready_observed,"early callback published before submit result");
  if(fail)invalid("submit");else CHECK(s_pcm.meta.samples==4096&&!s_pcm.meta.reason&&atomic_load(&s_pcm_state)==P_READY,"early callback valid result not completed");
 }
}
static void bounds(void)
{
 scenario="range,stale-sequence,capacity and immutable reads";reset();arm();populate(false,29);char out[1024];
 const char *bad[]={"txpcm_read 1 8192 2","txpcm_read 1 8190 4","txpcm_read 1 1 2","txpcm_read 1 0 1","txpcm_read 1 0 482","txpcm_read 1 0 0","txpcm_read 1 4294967295 4","txpcm_read 1 0 4294967296","txpcm_read -1 0 2","txpcm_read 1 0 2 extra"};
 for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++){CHECK(command(bad[i],out)>0&&strstr(out,"\"ok\":false"),"bad read accepted %s",bad[i]);}
 uint8_t guarded[544];memset(guarded,0xa5,sizeof(guarded));int n=usbh_txpcm_command("txpcm_read 1 0 480",(char*)guarded+8,511);CHECK(n>0&&strstr((char*)guarded+8,"response_capacity"),"undersized capacity accepted");for(unsigned i=0;i<8;i++)CHECK(guarded[i]==0xa5&&guarded[519+i]==0xa5,"capacity canary overwritten");
 arm();populate(false,29);command("txpcm_read 1 0 2",out);CHECK(strstr(out,"stale_sequence"),"old sequence served new snapshot");
}
static char threaded_reply[1024];static int threaded_result;
static void *reader_thread(void *arg){(void)arg;thread_kind=2;threaded_result=command("txpcm_read 1 0 480",threaded_reply);return NULL;}
static void *complete_thread(void *arg){thread_kind=1;stream_tx_xfer_done(arg);return NULL;}
static void *submit_thread(void *arg){thread_kind=3;_uac_submit_stream_transfer(arg);return NULL;}
static void concurrency(void)
{
 scenario="ARM cannot replace bytes during read";reset();arm();populate(false,29);pause_mode=2;pthread_t thread;pthread_create(&thread,NULL,reader_thread,NULL);wait_for(&paused);char out[1024];command("txpcm_arm",out);CHECK(strstr(out,"busy"),"ARM replaced active reader");atomic_store(&release_pause,true);pthread_join(thread,NULL);CHECK(threaded_result==512&&!memcmp(threaded_reply,"TXP1",4),"reader result changed generation");
 scenario="stream end during copy cannot publish readable partial bytes";reset();arm();fill(0,0,false);_uac_submit_stream_transfer(&transfers[0]);pause_mode=1;pthread_create(&thread,NULL,complete_thread,&transfers[0]);wait_for(&paused);_uac_capture_end(&iface);command("txpcm_read 1 0 2",out);CHECK(strstr(out,"not_ready"),"abort published data while worker still copying");atomic_store(&release_pause,true);pthread_join(thread,NULL);invalid("epoch");
 scenario="two submit contexts preserve real call order and flag reordering";reset();arm();fill(0,0,false);fill(1,144,false);block_submit=true;pthread_create(&thread,NULL,submit_thread,&transfers[0]);wait_for(&paused);CHECK(_uac_submit_stream_transfer(&transfers[1])==ESP_OK,"second producer blocked/changed submit");CHECK(submit_calls==2,"diagnostic serialized actual submits");stream_tx_xfer_done(&transfers[1]);atomic_store(&release_pause,true);pthread_join(thread,NULL);invalid("order");
}
int main(void){exact_roundtrip(false);exact_roundtrip(true);failures_and_epochs();early();bounds();concurrency();printf("%s %u checks, %u failures\n",failures?"FAIL":"PASS",checks,failures);return failures?1:0;}
