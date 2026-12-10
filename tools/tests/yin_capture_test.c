// SPDX-License-Identifier: Apache-2.0
// Actual one-shot capture functions and detector, with scheduling-only hooks.
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define EXT_RAM_BSS_ATTR
#include "yin_constants.inc"
static struct {
 float tune_buf[TUNE_N];uint16_t tune_hz10;int8_t tune_cents;
 uint8_t tune_note,tune_octave;int64_t tune_heard;
}a;
static atomic_llong clock_us;
static atomic_bool paused,release_pause;
static int pause_mode;
static _Thread_local int thread_kind;
static unsigned checks,failures;
static const char *scenario;
#define CHECK(condition,...) do{checks++;if(!(condition)){failures++;fprintf(stderr,"FAIL %s: ",scenario);fprintf(stderr,__VA_ARGS__);fputc('\n',stderr);}}while(0)
static int64_t esp_timer_get_time(void){return atomic_fetch_add(&clock_us,10);}
static void wait_for(atomic_bool *flag)
{
 struct timespec start,at;clock_gettime(CLOCK_MONOTONIC,&start);
 while(!atomic_load(flag)){sched_yield();clock_gettime(CLOCK_MONOTONIC,&at);if(at.tv_sec-start.tv_sec>3)abort();}
}
static void native_capture_pause(int mode)
{if(pause_mode==mode && thread_kind==mode){atomic_store(&paused,true);wait_for(&release_pause);}}
#include "yin_state.inc"
#include "yin_functions.inc"
static unsigned le32(const uint8_t *p){return p[0]|(unsigned)p[1]<<8|(unsigned)p[2]<<16|(unsigned)p[3]<<24;}
static int command(const char *text,char *out){memset(out,0,1024);return app_audio_yin_diag(text,out,1024);}
static void tone(float frequency)
{for(int i=0;i<TUNE_N;i++)a.tune_buf[i]=.1f*sinf(6.283185307179586f*frequency*i/REC_RATE+.37f);}
static uint32_t arm(void)
{char reply[1024];int n=command("yin_arm",reply);CHECK(n>0&&strstr(reply,"\"ok\":true"),"arm failed: %s",reply);return atomic_load(&s_yin_capture_seq);}
static void reset(void)
{
 memset(&a,0,sizeof(a));memset(&s_yin_capture,0,sizeof(s_yin_capture));
 atomic_store(&s_yin_capture_state,YIN_CAPTURE_IDLE);atomic_store(&s_yin_capture_seq,0);
 atomic_store(&clock_us,1000000);atomic_store(&paused,false);atomic_store(&release_pause,false);pause_mode=0;
}
static void roundtrip_and_bounds(void)
{
 scenario="exact frozen f32 and bounded self-describing chunks";reset();char reply[1024],text[64];
 tone(440);tune_detect();CHECK(atomic_load(&s_yin_capture_state)==YIN_CAPTURE_IDLE,"unarmed detector changed diagnostic state");
 for(unsigned i=0;i<YIN_CAPTURE_SAMPLES;i++)CHECK(s_yin_capture.samples[i]==0,"unarmed path copied samples");
 uint32_t seq=arm();CHECK(seq==1,"initial sequence");
 command("yin_arm",reply);CHECK(strstr(reply,"busy"),"repeated arm must be busy");
 command("yin_read 1 0 480",reply);CHECK(strstr(reply,"not_ready"),"armed read accepted");
 float expected[YIN_CAPTURE_SAMPLES];memcpy(expected,a.tune_buf+TUNE_N-YIN_CAPTURE_SAMPLES,sizeof(expected));
 tune_detect();CHECK(atomic_load(&s_yin_capture_state)==YIN_CAPTURE_READY,"real detector did not publish");
 CHECK(s_yin_capture.meta.accepted && a.tune_hz10>4390 && a.tune_hz10<4410,"real A4 result");
 CHECK(s_yin_capture.meta.capture_us<=s_yin_capture.meta.detect_us && s_yin_capture.meta.detect_us<=s_yin_capture.meta.done_us,"capture/detect/completion timestamps");
 CHECK(s_yin_capture.meta.previous.hz10>4390 && s_yin_capture.meta.result.hz10==a.tune_hz10,"previous/result metadata");
 memset(a.tune_buf,0,sizeof(a.tune_buf));
 uint8_t assembled[YIN_CAPTURE_BYTES];
 for(unsigned offset=0;offset<YIN_CAPTURE_BYTES;){
  unsigned bytes=YIN_CAPTURE_BYTES-offset;if(bytes>480)bytes=480;
  snprintf(text,sizeof(text),"yin_read %u %u %u",seq,offset,bytes);int n=command(text,reply);
  CHECK(n==(int)(32+bytes)&&n<=512,"bounded response length=%d",n);
  CHECK(!memcmp(reply,"YIN1",4)&&le32((uint8_t*)reply+4)==seq,"header magic/seq");
  CHECK(le32((uint8_t*)reply+8)==REC_RATE&&le32((uint8_t*)reply+12)==YIN_CAPTURE_SAMPLES,"header sample layout");
  CHECK(le32((uint8_t*)reply+16)==offset&&le32((uint8_t*)reply+20)==bytes&&le32((uint8_t*)reply+24)==YIN_CAPTURE_BYTES&&le32((uint8_t*)reply+28)==1,"header offset/count/type");
  memcpy(assembled+offset,reply+32,bytes);offset+=bytes;
 }
 CHECK(!memcmp(assembled,expected,sizeof(expected)),"frozen float32 bytes changed with live buffer");
 const char *bad[]={"yin_read 1 0 484","yin_read 1 1 4","yin_read 1 0 0","yin_read 1 5692 8",
  "yin_read 1 4294967295 4","yin_read 1 0 4294967295","yin_read 1 0 4294967296","yin_read -1 0 4","yin_read 1 0 4 garbage"};
 for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++){int n=command(bad[i],reply);CHECK(n>0&&strstr(reply,"\"ok\":false"),"bad request accepted: %s",bad[i]);}
 unsigned char guarded[64];memset(guarded,0xa5,sizeof(guarded));
 int n=app_audio_yin_diag("yin_read 1 0 480",(char*)guarded+8,40);
 CHECK(n>=0&&n<40,"capacity handling exceeded caller buffer");for(unsigned i=0;i<8;i++)CHECK(guarded[i]==0xa5&&guarded[48+i]==0xa5,"capacity canary overwritten");
 command("yin_info",reply);CHECK(strstr(reply,"f32le")&&strstr(reply,"\"accepted\":true"),"metadata format: %s",reply);
}
static void stale_and_rejected(void)
{
 scenario="stale sequence and rejected-versus-held pitch metadata";reset();char reply[1024];
 uint32_t seq=arm();tone(440);tune_detect();CHECK(seq==1,"first sequence");
 arm();tone(220);tune_detect();command("yin_read 1 0 4",reply);
 CHECK(strstr(reply,"stale_sequence"),"old sequence served newer bytes");
 command("yin_read 2 0 4",reply);CHECK(!memcmp(reply,"YIN1",4),"current sequence rejected");
 a.tune_hz10=1477;a.tune_cents=3;a.tune_note=2;a.tune_octave=3;a.tune_heard=900000;
 memset(a.tune_buf,0,sizeof(a.tune_buf));arm();tune_detect();
 CHECK(!s_yin_capture.meta.accepted&&s_yin_capture.meta.previous.hz10==1477&&s_yin_capture.meta.result.hz10==1477,"rejected recent pitch not marked held");
 atomic_store(&clock_us,2000000);arm();tune_detect();
 CHECK(!s_yin_capture.meta.accepted&&s_yin_capture.meta.previous.hz10==1477&&s_yin_capture.meta.result.hz10==0,"rejected old pitch did not expire in captured result");
 atomic_store(&clock_us,INT64_MAX-10000);s_yin_capture.meta.capture_us=INT64_MAX-5000;s_yin_capture.meta.detect_us=INT64_MAX-4000;s_yin_capture.meta.done_us=INT64_MAX-3000;
 s_yin_capture.meta.previous.heard_us=INT64_MAX-2000;s_yin_capture.meta.result.heard_us=INT64_MAX-1000;
 int n=command("yin_info",reply);CHECK(n>0&&n<=512,"long timestamp metadata overflowed bounded reply");
}
static void replay(void)
{
 yin_capture_meta_t expected=s_yin_capture.meta;
 float frozen[YIN_CAPTURE_SAMPLES];memcpy(frozen,s_yin_capture.samples,sizeof(frozen));
 memset(a.tune_buf,0xa5,sizeof(a.tune_buf));
 memcpy(a.tune_buf+TUNE_N-YIN_CAPTURE_SAMPLES,frozen,sizeof(frozen));
 a.tune_hz10=expected.previous.hz10;a.tune_cents=expected.previous.cents;
 a.tune_note=expected.previous.note;a.tune_octave=expected.previous.octave;
 a.tune_heard=expected.previous.heard_us;
 arm();atomic_store(&clock_us,expected.detect_us-10);tune_detect();
 yin_capture_meta_t actual=s_yin_capture.meta;
 CHECK(actual.detect_us==expected.detect_us,"replay used a different detector clock");
 CHECK(actual.accepted==expected.accepted,"replay changed accepted versus held distinction");
 CHECK(actual.result.hz10==expected.result.hz10&&actual.result.cents==expected.result.cents&&
       actual.result.note==expected.result.note&&actual.result.octave==expected.result.octave&&
       actual.result.heard_us==expected.result.heard_us,"frozen f32 bytes/previous pitch did not reproduce same C result");
 CHECK(!memcmp(frozen,s_yin_capture.samples,sizeof(frozen)),"replay float32 bytes changed");
}
static void reproducibility(void)
{
 scenario="same C replay from exact window, previous pitch and detector clock";
 for(int wave=0;wave<5;wave++){
  reset();tone(440);
  if(wave==1)for(int i=0;i<TUNE_N;i++)a.tune_buf[i]+=.045f*sinf(6.283185307179586f*(440.f/3)*i/REC_RATE);
  if(wave==2)for(int i=0;i<TUNE_N;i++)if(i%109<20)a.tune_buf[i]=0;
  if(wave>=3){memset(a.tune_buf,0,sizeof(a.tune_buf));a.tune_hz10=1477;a.tune_cents=4;a.tune_note=2;a.tune_octave=3;a.tune_heard=900000;}
  if(wave==4)atomic_store(&clock_us,2000000);
  arm();tune_detect();replay();
 }
}
static uint32_t concurrent_seq;
static char concurrent_reply[1024];static int concurrent_length;
static void *reader(void *unused)
{(void)unused;thread_kind=1;char cmd[64];snprintf(cmd,sizeof(cmd),"yin_read %u 0 480",concurrent_seq);concurrent_length=command(cmd,concurrent_reply);return NULL;}
static void *detector(void *unused){(void)unused;thread_kind=2;tune_detect();return NULL;}
static void concurrency(void)
{
 scenario="ARM cannot replace a snapshot during short read";reset();char reply[1024];concurrent_seq=arm();tone(440);tune_detect();
 pause_mode=1;pthread_t thread;pthread_create(&thread,NULL,reader,NULL);wait_for(&paused);
 command("yin_arm",reply);CHECK(strstr(reply,"busy"),"ARM raced an active read");
 CHECK(atomic_load(&s_yin_capture_seq)==concurrent_seq,"busy ARM changed generation");
 command("yin_info",reply);CHECK(strstr(reply,"reading"),"info read live metadata while reader owns it");
 atomic_store(&release_pause,true);pthread_join(thread,NULL);pause_mode=0;
 CHECK(concurrent_length==512&&le32((uint8_t*)concurrent_reply+4)==concurrent_seq,"reader got inconsistent generation");
 scenario="in-progress detection is never readable";
 arm();tone(220);pause_mode=2;atomic_store(&paused,false);atomic_store(&release_pause,false);
 pthread_create(&thread,NULL,detector,NULL);wait_for(&paused);
 command("yin_read 1 0 4",reply);CHECK(strstr(reply,"not_ready"),"read accepted WRITING data");
 command("yin_arm",reply);CHECK(strstr(reply,"busy"),"ARM raced active writer");
 atomic_store(&release_pause,true);pthread_join(thread,NULL);pause_mode=0;
 CHECK(atomic_load(&s_yin_capture_state)==YIN_CAPTURE_READY&&s_yin_capture.meta.seq==2&&s_yin_capture.meta.result.hz10>2190&&s_yin_capture.meta.result.hz10<2210,"same-detector result publication failed");
}
int main(void){roundtrip_and_bounds();stale_and_rejected();reproducibility();concurrency();printf("%s %u checks, %u failures\n",failures?"FAIL":"PASS",checks,failures);return failures?1:0;}
