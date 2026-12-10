// SPDX-License-Identifier: Apache-2.0
// Native execution of actual WAV diagnostics, IO loop and start/stop functions.
#include <limits.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "fixture_paths.inc"
#include "app_audio_codec.h"
#include "app_types.h"
#define EXT_RAM_BSS_ATTR
#define WAV_HEADER 44
#define REC_RATE 16000
#define RATE 48000
#define VOICES 8
#define V_OFF 0
#define REC_MIN_FREE_KB 512
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define portMAX_DELAY UINT_MAX
static const char *TAG="native";
static const char *const DIRS[PM__COUNT]={"photos","rec","notes","lapse"};
typedef struct {uint32_t step,pos;int16_t prev;}rs_t;
typedef struct {uint8_t data[8192];size_t count,capacity;}stream_t;
static stream_t rec_stream,play_stream;
static struct {
 pthread_mutex_t *lock,*import_lock,*import_done;void *io_task,*task,*rec_sb,*play_sb,*notes;
 bool recording,playing,monitoring,tuning,rec_failed,tone_pending;FILE *rec_f,*play_f,*play_next;char rec_path[APP_PATH_MAX],playing_name[NATIVE_PLAYING_NAME_CAP],play_next_name[APP_FILE_NAME];
 app_audio_encoder_t *rec_encoder;app_audio_decoder_t *play_decoder;
 uint32_t rec_bytes,rec_pcm_samples,rec_samples,rec_lost,play_rate,play_total_ms;
 int rec_acc,rec_n,tone_left;int64_t play_frames_out;uint8_t play_ch;struct{unsigned stage;}v[VOICES];
 rs_t rs_play;struct{int count;}play_fifo;
 bool play_drive,play_next_drive;
 atomic_bool rec_close,play_switch,play_flush,play_ready;atomic_uint play_gen,read_gen,eof_gen;
}a;
static int16_t s_io_buf[2048];
static pthread_mutex_t engine_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t import_lock=PTHREAD_MUTEX_INITIALIZER,import_done=PTHREAD_MUTEX_INITIALIZER;
static atomic_bool import_done_ready;
static atomic_bool paused,release_pause,engine_blocked,fail_lock;
static atomic_uint opens,created_names;
static bool pause_close,pause_read,inject_short,store_ok=true;
static bool pause_decoder_open,pause_decoder_read,encoder_fail_open,encoder_fail_write,encoder_fail_close,decoder_fail_open;
static unsigned enc_opens,enc_closes,dec_opens,dec_closes;static int64_t grew_bytes;
static int64_t time_offset;
static _Thread_local int thread_kind,notify_count;
static unsigned checks,failures;
static const char *scenario;
#define CHECK(c,...) do{checks++;if(!(c)){failures++;fprintf(stderr,"FAIL %s: ",scenario);fprintf(stderr,__VA_ARGS__);fputc('\n',stderr);}}while(0)
static void wait_for_sec(atomic_bool *flag,const char *name,int sec)
{
 struct timespec begin,now;clock_gettime(CLOCK_MONOTONIC,&begin);
 while(!atomic_load(flag)){sched_yield();clock_gettime(CLOCK_MONOTONIC,&now);if(now.tv_sec-begin.tv_sec>sec){fprintf(stderr,"WAIT_TIMEOUT %s\n",name);abort();}}
}
static void wait_for(atomic_bool *flag,const char *name){wait_for_sec(flag,name,3);}
static FILE *native_fopen(const char *path,const char *mode){atomic_fetch_add(&opens,1);return fopen(path,mode);}
static int native_fclose(FILE *f)
{
 if(pause_close&&thread_kind==2){
  // A real local FILE* remains in-flight after all visible global fields clear.
  a.play_f=NULL;atomic_store(&paused,true);wait_for_sec(&release_pause,"release local close",6);
 }
 return fclose(f);
}
static size_t native_fread(void *out,size_t size,size_t count,FILE *f)
{
 if(pause_read&&thread_kind==1&&size==1&&count==480){atomic_store(&paused,true);wait_for_sec(&release_pause,"release bounded read",6);}
 if(inject_short&&size==1&&count==480)return fread(out,size,count-4,f);
 return fread(out,size,count,f);
}
static int xSemaphoreTake(pthread_mutex_t *lock,unsigned timeout){if(lock==&import_done){if(atomic_exchange(&import_done_ready,false))return 1;if(timeout)usleep(1000);return 0;}if(atomic_load(&fail_lock))return 0;return pthread_mutex_lock(lock)==0;}
static void xSemaphoreGive(pthread_mutex_t *lock){if(lock==&import_done){atomic_store(&import_done_ready,true);return;}pthread_mutex_unlock(lock);}
static void vTaskDelay(unsigned ticks){(void)ticks;if(thread_kind==3)atomic_store(&engine_blocked,true);usleep(1000);}
static unsigned ulTaskNotifyTake(int clear,unsigned timeout){(void)clear;(void)timeout;if(notify_count++)pthread_exit(NULL);return 1;}
static void xTaskNotifyGive(void *task){(void)task;}
static unsigned uxQueueMessagesWaiting(void *queue){(void)queue;return 1;}
static size_t xStreamBufferReceive(void *s,void *p,size_t n,unsigned timeout){(void)timeout;stream_t *b=s;if(n>b->count)n=b->count;memcpy(p,b->data,n);memmove(b->data,b->data+n,b->count-n);b->count-=n;return n;}
static size_t xStreamBufferSend(void *s,const void *p,size_t n,unsigned timeout){(void)timeout;stream_t *b=s;if(n>b->capacity-b->count)n=b->capacity-b->count;memcpy(b->data+b->count,p,n);b->count+=n;return n;}
static size_t xStreamBufferSpacesAvailable(void *s){stream_t *b=s;return b->capacity-b->count;}
static void xStreamBufferReset(void *s){((stream_t*)s)->count=0;}
static bool usbh_drive_begin(void){return true;}
static void usbh_drive_end(void){}
static int64_t esp_timer_get_time(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (int64_t)t.tv_sec*1000000+t.tv_nsec/1000+time_offset;}
static void native_log(const char *tag,const char *format,...){(void)tag;(void)format;}
#define ESP_LOGW(...) native_log(__VA_ARGS__)
#define ESP_LOGI(...) native_log(__VA_ARGS__)
static const char *esp_err_to_name(esp_err_t err){(void)err;return "injected_error";}
static void app_store_grew(int64_t bytes){grew_bytes+=bytes;}
static void app_store_changed(int kind,const char *name){(void)kind;(void)name;}
static void app_store_info(uint32_t *total,uint32_t *free_kb){*total=100000;*free_kb=90000;}
static bool app_store_ok(void){return store_ok;}
static unsigned reserved_next=100;
static bool app_store_new_name(int kind,char *name,int cap){(void)kind;atomic_fetch_add(&created_names,1);snprintf(name,cap,"R%04u.opus",reserved_next++);return true;}
static void usbh_drive_path(const char *name,char *path,int cap){snprintf(path,cap,USBH_DRIVE_PATH "/%s",name);}
#define fopen native_fopen
#define fclose native_fclose
#define fread native_fread

/* Codec doubles exercise the real engine's ownership and handoff. The codec
 * component has its own format/bitstream tests; no firmware SDK is built here. */
struct app_audio_encoder{FILE *file;bool failed;};
struct app_audio_decoder{FILE *file;uint8_t first[4];bool pending;};
static void codec_owner(void)
{
 CHECK(thread_kind==2,"codec ran outside IO worker");
 int locked=pthread_mutex_trylock(&engine_lock);CHECK(locked==0,"codec ran under audio lock");if(!locked)pthread_mutex_unlock(&engine_lock);
}
esp_err_t app_audio_encoder_open(FILE *file,app_audio_encoder_t **out)
{
 codec_owner();enc_opens++;*out=NULL;if(encoder_fail_open)return ESP_FAIL;
 *out=calloc(1,sizeof(**out));if(!*out)abort();(*out)->file=file;fwrite("OggShead",1,8,file);return ESP_OK;
}
esp_err_t app_audio_encoder_write(app_audio_encoder_t *enc,const int16_t *pcm,size_t samples)
{
 (void)pcm;(void)samples;codec_owner();if(encoder_fail_write){enc->failed=true;return ESP_FAIL;}return fwrite("PAGE",1,4,enc->file)==4?ESP_OK:ESP_FAIL;
}
esp_err_t app_audio_encoder_close(app_audio_encoder_t *enc)
{
 codec_owner();enc_closes++;bool failed=enc->failed||encoder_fail_close;if(!failed)fwrite("EOS!",1,4,enc->file);free(enc);return failed?ESP_FAIL:ESP_OK;
}
esp_err_t app_audio_file_info(FILE *file,const char *name,app_audio_info_t *info)
{
 long at=ftell(file);uint8_t h[4];if(at<0||fseek(file,0,SEEK_SET)||fread(h,1,4,file)!=4||fseek(file,at,SEEK_SET))return ESP_FAIL;
 *info=(app_audio_info_t){.rate=strstr(name,".mp3")?44100:16000,.channels=strstr(name,".mp3")?2:1,.bits=16,.duration_ms=64};return ESP_OK;
}
esp_err_t app_audio_decoder_open(FILE *file,const char *name,app_audio_decoder_t **out,app_audio_info_t *info)
{
 codec_owner();dec_opens++;*out=NULL;if(decoder_fail_open)return ESP_FAIL;
 *out=calloc(1,sizeof(**out));if(!*out)abort();(*out)->file=file;fseek(file,0,SEEK_SET);
 if(fread((*out)->first,1,4,file)!=4){free(*out);*out=NULL;return ESP_FAIL;}(*out)->pending=true;
 app_audio_file_info(file,name,info);
 if(pause_decoder_open){atomic_store(&paused,true);wait_for(&release_pause,"release decoder open");}
 return ESP_OK;
}
esp_err_t app_audio_decoder_read(app_audio_decoder_t *dec,int16_t *pcm,size_t capacity,size_t *got)
{
 codec_owner();*got=0;
 if(pause_decoder_read){atomic_store(&paused,true);wait_for(&release_pause,"release decoder read");}
 if(dec->pending){memcpy(pcm,dec->first,4);dec->pending=false;*got=4;}else *got=fread(pcm,1,capacity,dec->file);
 return ESP_OK;
}
void app_audio_decoder_close(app_audio_decoder_t *dec){codec_owner();dec_closes++;free(dec);}
#include "wav_functions.inc"

static uint8_t expected_file[44+2048];
static uint8_t compressed[640];
static unsigned le32(const uint8_t *p){return p[0]|(unsigned)p[1]<<8|(unsigned)p[2]<<16|(unsigned)p[3]<<24;}
static void wav_header(uint8_t *h,uint32_t data,uint32_t rate,uint16_t ch)
{
 memset(h,0,44);memcpy(h,"RIFF",4);memcpy(h+4,&data,4);memcpy(h+8,"WAVEfmt ",8);
 uint32_t fmt=16,byte_rate=rate*ch*2;uint16_t pcm=1,align=ch*2,bits=16;
 memcpy(h+16,&fmt,4);memcpy(h+20,&pcm,2);memcpy(h+22,&ch,2);memcpy(h+24,&rate,4);
 memcpy(h+28,&byte_rate,4);memcpy(h+32,&align,2);memcpy(h+34,&bits,2);memcpy(h+36,"data",4);memcpy(h+40,&data,4);
}
static void fixture(const char *path)
{
 wav_header(expected_file,UINT32_MAX,REC_RATE,1);for(unsigned i=44;i<sizeof(expected_file);i++)expected_file[i]=(uint8_t)(i*37);
 FILE *f=fopen(path,"wb");if(!f)abort();if(fwrite(expected_file,1,sizeof(expected_file),f)!=sizeof(expected_file))abort();fclose(f);
}
static void compressed_fixture(const char *name)
{
 char path[APP_PATH_MAX];snprintf(path,sizeof(path),APP_STORE_ROOT "/rec/%s",name);
 for(unsigned i=0;i<sizeof(compressed);i++)compressed[i]=(uint8_t)(i*29+7);memcpy(compressed,"OggS",4);
 FILE *f=fopen(path,"wb");if(!f||fwrite(compressed,1,sizeof(compressed),f)!=sizeof(compressed))abort();fclose(f);
}
static void reset(void)
{
 memset(&a,0,sizeof(a));a.lock=&engine_lock;a.import_lock=&import_lock;a.import_done=&import_done;a.io_task=a.task=(void*)1;a.rec_sb=&rec_stream;a.play_sb=&play_stream;
 memset(&s_import,0,sizeof(s_import));atomic_store(&import_done_ready,false);time_offset=0;
 rec_stream.count=play_stream.count=0;rec_stream.capacity=play_stream.capacity=sizeof(play_stream.data);
 atomic_store(&s_wav_io_users,0);atomic_store(&paused,false);atomic_store(&release_pause,false);atomic_store(&engine_blocked,false);
 atomic_store(&fail_lock,false);atomic_store(&opens,0);atomic_store(&created_names,0);pause_close=pause_read=inject_short=false;store_ok=true;thread_kind=notify_count=0;
 pause_decoder_open=pause_decoder_read=encoder_fail_open=encoder_fail_write=encoder_fail_close=decoder_fail_open=false;
 enc_opens=enc_closes=dec_opens=dec_closes=0;grew_bytes=0;
}
static int command(const char *text,char *out,size_t cap){memset(out,0,1024);return app_audio_wav_diag(text,out,cap);}
static void paths_and_boundaries(void)
{
 scenario="validated PM_REC exact bytes and boundary replies";reset();char out[1024],text[128];
 int n=command("wav_info R0009.wav",out,sizeof(out));CHECK(n>0&&n<512&&strstr(out,"\"file_bytes\":2092")&&strstr(out,"\"data_bytes\":2048")&&strstr(out,"\"data_offset\":44"),"streaming WAV info invalid: %s",out);
 uint8_t assembled[sizeof(expected_file)];
 for(unsigned offset=0;offset<sizeof(expected_file);){unsigned count=sizeof(expected_file)-offset;if(count>480)count=480;
  snprintf(text,sizeof(text),"wav_read R0009.wav %u %u",offset,count);n=command(text,out,sizeof(out));
  CHECK(n==(int)(32+count)&&n<=512&&!memcmp(out,"WAV1",4),"bounded chunk length/magic");
  const uint8_t *b=(uint8_t*)out;CHECK(le32(b+4)==sizeof(expected_file)&&le32(b+8)==offset&&le32(b+12)==count,"file/offset/count header");
  CHECK(le32(b+16)==16000&&le32(b+20)==1&&le32(b+24)==16&&le32(b+28)==1,"format header");
  memcpy(assembled+offset,out+32,count);offset+=count;
 }
 CHECK(!memcmp(assembled,expected_file,sizeof(assembled)),"exact WAV header/data did not roundtrip");
 n=command("wav_read R0009.wav 2091 1",out,sizeof(out));CHECK(n==33&&(uint8_t)out[32]==expected_file[2091],"last single byte rejected");
 const char *bad[]={"wav_read R0009.wav 2092 1","wav_read R0009.wav 2090 3","wav_read R0009.wav 0 0","wav_read R0009.wav 0 481","wav_read R0009.wav -1 4","wav_read R0009.wav 4294967295 4","wav_read R0009.wav 0 4294967296","wav_read R0009.wav 0 4 junk","wav_info R0009.wav junk"};
 for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++){n=command(bad[i],out,sizeof(out));CHECK(n>0&&strstr(out,"\"ok\":false"),"bad boundary served: %s",bad[i]);CHECK(atomic_load(&s_wav_io_users)==0,"error leaked lease");}
 unsigned char guard[544];memset(guard,0xa5,sizeof(guard));n=app_audio_wav_diag("wav_read R0009.wav 0 480",(char*)guard+8,511);
 CHECK(n>0&&strstr((char*)guard+8,"response_capacity"),"511-byte capacity accepted512-byte result");for(int i=0;i<8;i++)CHECK(guard[i]==0xa5&&guard[519+i]==0xa5,"capacity canary overwritten");
 scenario="invalid path rejected before any filesystem access";
 const char *paths[]={"../secret.wav","/secret.wav","sub/secret.wav","sub\\secret.wav","..wav",".wav","R0009.WAV","%2e%2e%2fsecret.wav","C:secret.wav","secret\t.wav","R0009.wav/extra","R0009..wav"};
 for(unsigned i=0;i<sizeof(paths)/sizeof(paths[0]);i++){snprintf(text,sizeof(text),"wav_info %s",paths[i]);unsigned before=atomic_load(&opens);n=command(text,out,sizeof(out));CHECK(n>0&&strstr(out,"\"ok\":false"),"invalid path accepted: %s",paths[i]);CHECK(atomic_load(&opens)==before,"invalid path reached fopen: %s",paths[i]);}
 memset(text,'a',sizeof(text));memcpy(text,"wav_info ",9);memcpy(text+9+47-4,".wav",4);text[9+47]=0;n=command(text,out,sizeof(out));CHECK(n>0&&strstr(out,"not_pcm16_wav"),"47-byte valid basename not bounded/accepted for lookup");
 text[9+47]='a';text[9+48]=0;n=command(text,out,sizeof(out));CHECK(n>0&&strstr(out,"invalid_argument"),"48-byte name accepted");
}
static void rejection_and_errors(void)
{
 scenario="active engine or pending close refused without filesystem access";char out[1024];
 for(int mode=0;mode<8;mode++){
  reset();switch(mode){case 0:a.recording=true;break;case 1:a.playing=true;break;case 2:a.rec_close=true;break;case 3:a.play_switch=true;break;case 4:a.play_flush=true;break;case 5:a.rec_f=(FILE*)1;break;case 6:a.play_f=(FILE*)1;break;case 7:a.play_next=(FILE*)1;break;}
  command("wav_read R0009.wav 0 480",out,sizeof(out));CHECK(strstr(out,"busy"),"active state%d accepted",mode);CHECK(atomic_load(&opens)==0,"active state%d reached filesystem",mode);CHECK(atomic_load(&s_wav_io_users)==0,"busy state leaked lease");
 }
 scenario="storage short-read and lock failure never produce successful bytes";reset();inject_short=true;
 command("wav_read R0009.wav 0 480",out,sizeof(out));CHECK(strstr(out,"short_read"),"short read declared a successful chunk");CHECK(atomic_load(&s_wav_io_users)==0,"short read leaked lease");
 inject_short=false;atomic_store(&fail_lock,true);command("wav_info R0009.wav",out,sizeof(out));CHECK(strstr(out,"busy")&&atomic_load(&s_wav_io_users)==0,"lock failure leaked lease");atomic_store(&fail_lock,false);
 a.lock=NULL;command("wav_info R0009.wav",out,sizeof(out));CHECK(strstr(out,"busy")&&atomic_load(&s_wav_io_users)==0,"uninitialised lock leaked lease");a.lock=&engine_lock;
 command("wav_info missing.wav",out,sizeof(out));CHECK(strstr(out,"not_pcm16_wav")&&atomic_load(&s_wav_io_users)==0,"missing file leaked lease");
}
static void *once_io(void *arg){(void)arg;thread_kind=2;notify_count=0;io_task(NULL);return NULL;}
static void cycle_io(void){pthread_t io;pthread_create(&io,NULL,once_io,NULL);pthread_join(io,NULL);}
static void local_close(void)
{
 scenario="in-flight local close remains busy after globals and switch clear";reset();char out[1024];
 a.play_f=fopen(APP_STORE_ROOT "/rec/R0009.wav","rb");a.play_switch=true;pause_close=true;
 pthread_t thread;pthread_create(&thread,NULL,once_io,NULL);wait_for(&paused,"in-flight real close");
 CHECK(a.play_f==NULL&&!a.playing&&!atomic_load(&a.play_switch),"test did not clear visible file state");
 unsigned before=atomic_load(&opens);command("wav_info R0009.wav",out,sizeof(out));
 CHECK(strstr(out,"busy"),"in-flight local close served a file");CHECK(atomic_load(&opens)==before,"filesystem accessed while local close is in-flight");
 atomic_store(&release_pause,true);pthread_join(thread,NULL);pause_close=false;
 CHECK(atomic_load(&s_wav_io_users)==0,"IO loop leaked its lease");a.play_flush=false;
 command("wav_info R0009.wav",out,sizeof(out));CHECK(strstr(out,"\"ok\":true"),"quiescent close did not permit read");
}
static char read_result[1024];static int read_length;static bool start_result;
static void *reader(void *arg){(void)arg;thread_kind=1;read_length=command("wav_read R0009.wav 0 480",read_result,sizeof(read_result));return NULL;}
static void *starter(void *arg){(void)arg;thread_kind=3;start_result=f_rec_start(NULL);return NULL;}
static void start_vs_read(void)
{
 scenario="concurrent start waits for read lease before taking audio lock";reset();pause_read=true;
 pthread_t reading,starting;pthread_create(&reading,NULL,reader,NULL);wait_for(&paused,"bounded read owns lease");
 pthread_create(&starting,NULL,starter,NULL);wait_for(&engine_blocked,"start must wait on gate before lock");
 CHECK(atomic_load(&created_names)==0&&!a.recording,"start touched files before read lease ended");CHECK(atomic_load(&s_wav_io_users)==WAV_DIAG_LEASE,"start replaced exclusive read lease");
 atomic_store(&release_pause,true);pthread_join(reading,NULL);pthread_join(starting,NULL);pause_read=false;
 CHECK(read_length==512&&!memcmp(read_result,"WAV1",4),"concurrent start corrupted bounded read");
 CHECK(start_result&&a.recording&&a.rec_f&&atomic_load(&s_wav_io_users)==0,"start failed or leaked lease after read");
 f_rec_stop(NULL);pthread_t io;pthread_create(&io,NULL,once_io,NULL);pthread_join(io,NULL);
 CHECK(!a.rec_f&&!atomic_load(&a.rec_close)&&atomic_load(&s_wav_io_users)==0,"record close did not finish/release");
}
static void control_release(void)
{
 scenario="actual file controls release lease on success and every refusal";reset();
 store_ok=false;CHECK(!f_rec_start(NULL)&&atomic_load(&s_wav_io_users)==0,"record start failure leaked lease");store_ok=true;
 CHECK(!f_play_start(NULL,PM_REC,"missing.wav")&&atomic_load(&s_wav_io_users)==0,"play open failure leaked lease");
 CHECK(f_play_start(NULL,PM_REC,"R0009.wav")&&atomic_load(&s_wav_io_users)==0,"play start leaked lease");
 f_play_stop(NULL);CHECK(atomic_load(&s_wav_io_users)==0,"play stop leaked lease");
 pthread_t io;pthread_create(&io,NULL,once_io,NULL);pthread_join(io,NULL);CHECK(atomic_load(&s_wav_io_users)==0,"IO handoff leaked lease");a.play_flush=false;
 char out[1024];command("wav_info R0009.wav",out,sizeof(out));CHECK(strstr(out,"\"ok\":true"),"stopped controls left inaccessible file");
}

static void generic_diagnostics(void)
{
 scenario="AUD1 bounded raw bytes for WAV, Opus, Ogg and MP3";reset();char out[1024],text[160];
 const char *names[]={"R0009.wav","R0011.opus","R0012.mp3","R0013.ogg"};
 for(unsigned i=0;i<4;i++){
  snprintf(text,sizeof(text),"audio_info %s",names[i]);memset(out,0,sizeof(out));int n=app_audio_file_diag(text,out,sizeof(out));
  CHECK(n>0&&strstr(out,"\"header\":\"AUD1\"")&&strstr(out,"\"chunk_max\":480"),"generic info protocol missing: %s",out);
  snprintf(text,sizeof(text),"audio_read %s 0 480",names[i]);n=app_audio_file_diag(text,out,sizeof(out));
  CHECK(n==512&&!memcmp(out,"AUD1",4),"generic chunk size or magic");
  const uint8_t *b=(uint8_t*)out;unsigned format=i==0?1:i==2?3:2;
  CHECK(le32(b+4)==(i==0?sizeof(expected_file):sizeof(compressed))&&le32(b+8)==0&&le32(b+12)==480,"generic size/offset/count");
  CHECK(le32(b+16)==format&&le32(b+20)==1&&le32(b+24)==32&&le32(b+28)==0,"generic protocol header");
  CHECK(!memcmp(out+32,i==0?expected_file:compressed,480),"generic chunk did not preserve original file bytes");
 }
 const char *bad[]={"audio_info ../R0011.opus","audio_info .opus","audio_info a..mp3","audio_info a.txt","audio_read R0012.mp3 639 2","audio_read R0012.mp3 0 481","audio_read R0012.mp3 0 0","audio_read R0012.mp3 -1 4","audio_read R0012.mp3 0 4294967296"};
 for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++){memset(out,0,sizeof(out));int n=app_audio_file_diag(bad[i],out,sizeof(out));CHECK(n>0&&strstr(out,"\"ok\":false"),"invalid generic request accepted: %s",bad[i]);}
 inject_short=true;app_audio_file_diag("audio_read R0012.mp3 0 480",out,sizeof(out));CHECK(strstr(out,"short_read"),"generic short read declared a successful chunk");inject_short=false;
 a.monitoring=true;app_audio_file_diag("audio_info R0012.mp3",out,sizeof(out));CHECK(strstr(out,"busy"),"monitoring engine accepted generic read");a.monitoring=false;
 a.tuning=true;command("wav_info R0009.wav",out,sizeof(out));CHECK(strstr(out,"busy"),"tuning engine accepted WAV read");a.tuning=false;
 a.tone_left=1;command("wav_info R0009.wav",out,sizeof(out));CHECK(strstr(out,"busy"),"tone accepted WAV read");a.tone_left=0;
 a.v[0].stage=1;app_audio_file_diag("audio_info R0012.mp3",out,sizeof(out));CHECK(strstr(out,"busy"),"synth accepted generic read");a.v[0].stage=V_OFF;
 a.notes=(void*)1;command("wav_info R0009.wav",out,sizeof(out));CHECK(strstr(out,"busy"),"pending note accepted WAV read");a.notes=NULL;
}

static void record_codec_lifecycle(void)
{
 scenario="record encoder stays on IO worker, drains tail and accounts compressed bytes";reset();int16_t pcm[320]={0};
 CHECK(f_rec_start(NULL)&&enc_opens==0,"record control initialized encoder");
 xStreamBufferSend(a.rec_sb,pcm,sizeof(pcm),0);cycle_io();CHECK(a.recording&&enc_opens==1&&!enc_closes,"record IO did not keep encoder alive");
 xStreamBufferSend(a.rec_sb,pcm,160,0);f_rec_stop(NULL);cycle_io();
 CHECK(!a.rec_f&&!a.rec_encoder&&!a.rec_close&&enc_closes==1,"record tail did not release borrowed file and encoder");
 CHECK(a.rec_pcm_samples==400&&a.rec_bytes==20&&grew_bytes==20,"PCM duration was confused with compressed disk bytes");
 struct stat st;CHECK(!stat(a.rec_path,&st)&&st.st_size==20,"compressed size accounting differs from file");
 for(int mode=0;mode<3;mode++){
  reset();encoder_fail_open=mode==0;encoder_fail_write=mode==1;encoder_fail_close=mode==2;
  CHECK(f_rec_start(NULL),"record error case did not start");xStreamBufferSend(a.rec_sb,pcm,sizeof(pcm),0);
  if(mode==2)f_rec_stop(NULL);cycle_io();
  CHECK(!a.recording&&!a.rec_f&&!a.rec_encoder&&!a.rec_close&&a.rec_failed,"record error left engine or file active");
  CHECK(enc_opens==1&&enc_closes==(mode!=0),"encoder error leaked or double-closed handle");
  if(mode<2)CHECK(stat(a.rec_path,&st)!=0&&grew_bytes==0,"failed empty recording was not cleaned");
  else CHECK(!stat(a.rec_path,&st)&&st.st_size==12&&grew_bytes==12,"useful partial take was discarded or miscounted");
 }
}

static void playback_codec_lifecycle(void)
{
 scenario="decoder initializes before flush and retains the probed first frame";reset();
 CHECK(f_play_start(NULL,PM_REC,"R0012.mp3")&&!dec_opens&&!a.play_ready,"play control initialized decoder");cycle_io();
 CHECK(dec_opens==1&&a.play_ready&&a.play_flush&&a.play_rate==44100&&a.play_ch==2&&a.play_total_ms==64,"format was not published before flush");
 CHECK(play_stream.count==0,"decoded PCM was queued before audio flush");play_flush();cycle_io();
 CHECK(play_stream.count==sizeof(compressed)&&!memcmp(play_stream.data,compressed,sizeof(compressed)),"probed first PCM frame was dropped");
 CHECK(!a.play_f&&!a.play_decoder&&dec_closes==1&&a.eof_gen==a.play_gen,"EOF did not close decoder and file");
 f_play_stop(NULL);cycle_io();play_flush();

 scenario="a new selection during decoder open discards only its predecessor";reset();
 f_play_start(NULL,PM_REC,"R0012.mp3");pause_decoder_open=true;pthread_t io;pthread_create(&io,NULL,once_io,NULL);wait_for(&paused,"decoder opening");
 CHECK(f_play_start(NULL,PM_REC,"R0011.opus"),"new selection blocked by codec initialization");
 atomic_store(&release_pause,true);pthread_join(io,NULL);pause_decoder_open=false;
 CHECK(!a.play_f&&a.play_next&&a.play_switch&&!a.play_ready&&dec_closes==1,"stale decoder was published or newest file lost");
 cycle_io();CHECK(a.play_rate==16000&&a.play_ch==1&&a.play_ready,"latest decoder format lost");play_flush();cycle_io();f_play_stop(NULL);cycle_io();play_flush();

 scenario="a stop during a blocked decode never queues stale PCM";reset();
 f_play_start(NULL,PM_REC,"R0012.mp3");cycle_io();play_flush();pause_decoder_read=true;pthread_create(&io,NULL,once_io,NULL);wait_for(&paused,"decoder reading");
 f_play_stop(NULL);atomic_store(&release_pause,true);pthread_join(io,NULL);pause_decoder_read=false;
 CHECK(play_stream.count==0&&a.eof_gen!=a.play_gen,"stale generation published PCM or EOF");cycle_io();play_flush();CHECK(!a.play_f&&!a.play_decoder&&dec_closes==1,"stop leaked decoder");

 scenario="unsupported playback closes its borrowed file asynchronously";reset();decoder_fail_open=true;f_play_start(NULL,PM_REC,"R0012.mp3");cycle_io();
 CHECK(!a.playing&&!a.play_f&&!a.play_decoder&&!a.playing_name[0],"failed decoder left a playing file");play_flush();
}

static void drive_fixture(const char *name)
{
 char path[PATH_MAX];snprintf(path,sizeof(path),USBH_DRIVE_PATH "/%s",name);
 for(char *slash=path+strlen(USBH_DRIVE_PATH);(slash=strchr(slash,'/'));slash++){
  *slash=0;if(mkdir(path,0700)&&errno!=EEXIST)abort();*slash='/';
 }
 FILE *f=fopen(path,"wb");if(!f||fwrite(compressed,1,sizeof(compressed),f)!=sizeof(compressed))abort();fclose(f);
}

static void playback_identity(void)
{
 scenario="full drive identity, same basenames and explicit capacity limits";reset();
 CHECK(sizeof(a.playing_name)==sizeof(((app_snapshot_t*)0)->playing_name),"engine and snapshot identity capacities differ");
 CHECK(sizeof(a.playing_name)==APP_PATH_MAX,"identity cannot hold the UI relative-path limit");
 const char *names[]={"music/song.mp3","other/song.mp3"};
 for(unsigned i=0;i<2;i++){
  drive_fixture(names[i]);CHECK(f_play_start(NULL,PM__COUNT,names[i]),"drive file did not start");
  CHECK(a.playing&&!strcmp(a.playing_name,names[i]),"drive playback lost relative identity: %s",a.playing_name);
  CHECK(!strcmp(a.play_next_name,"song.mp3"),"decoder handoff lost its basename");
 }
 f_play_stop(NULL);cycle_io();play_flush();CHECK(!a.playing&&!a.playing_name[0]&&!a.play_next,"stop left an active identity or file");

 char longest[APP_PATH_MAX];memset(longest,'d',sizeof(longest));longest[50]=longest[101]=longest[150]='/';memcpy(longest+151,"song.mp3",9);
 drive_fixture(longest);CHECK(f_play_start(NULL,PM__COUNT,longest),"maximum relative path did not start");
 CHECK(!strcmp(a.playing_name,longest),"maximum relative identity was truncated");
 char overflow[APP_PATH_MAX+1];memset(overflow,'e',sizeof(overflow));overflow[50]=overflow[101]=overflow[151]='/';memcpy(overflow+152,"song.mp3",9);
 unsigned before=atomic_load(&opens);CHECK(!f_play_start(NULL,PM__COUNT,overflow),"oversize relative identity was accepted");
 CHECK(atomic_load(&opens)==before,"oversize identity reached the filesystem");
 CHECK(!strcmp(a.playing_name,longest),"rejected start replaced the active identity");
 char basename[APP_FILE_NAME+1];memset(basename,'x',sizeof(basename));memcpy(basename+sizeof(basename)-5,".mp3",5);
 before=atomic_load(&opens);CHECK(!f_play_start(NULL,PM__COUNT,basename),"oversize decoder basename was accepted");
 CHECK(atomic_load(&opens)==before,"oversize basename reached the filesystem");
 CHECK(!f_play_start(NULL,PM__COUNT,"")&&!f_play_start(NULL,PM__COUNT,NULL),"empty identity accepted");
 f_play_stop(NULL);cycle_io();play_flush();
 CHECK(f_play_start(NULL,PM_REC,"R0012.mp3")&&!strcmp(a.playing_name,"R0012.mp3"),"recording basename identity changed");
 f_play_stop(NULL);cycle_io();play_flush();
}

typedef struct{const uint8_t *request;size_t bytes;char *out;int length;}import_call_t;
static void *import_caller(void *arg){import_call_t *call=arg;thread_kind=4;call->length=app_audio_import_diag(call->request,call->bytes,call->out,512);return NULL;}
static int submit_import(const uint8_t *request,size_t bytes,char *out)
{
 import_call_t call={request,bytes,out,0};pthread_t rpc;pthread_create(&rpc,NULL,import_caller,&call);wait_for(&s_import.pending,"import request copied");cycle_io();pthread_join(rpc,NULL);return call.length;
}
static void import_header(uint8_t *request,unsigned op,unsigned token)
{
 memset(request,0,AUDIO_IMPORT_REQUEST_MAX);memcpy(request,"AUI1",4);yin_capture_le32(request+4,op);yin_capture_le32(request+8,token);
}
static void import_begin(uint8_t *request,unsigned crc,char *out)
{
 import_header(request,1,3);yin_capture_le32(request+12,sizeof(compressed));yin_capture_le32(request+16,crc);submit_import(request,20,out);
}
static void import_append(uint8_t *request,unsigned offset,unsigned count,char *out)
{
 import_header(request,2,s_import.token);yin_capture_le32(request+12,offset);memcpy(request+16,compressed+offset,count);submit_import(request,16+count,out);
}
static void import_lifecycle(void)
{
 scenario="single IO import validates CRC, ordering and atomic publication";reset();uint8_t request[AUDIO_IMPORT_REQUEST_MAX];char out[512];
 CHECK((import_crc32(UINT32_MAX,(const uint8_t*)"123456789",9)^UINT32_MAX)==0xcbf43926,"CRC differs from zlib IEEE CRC32");
 import_begin(request,0xe0ef8a01,out);CHECK(strstr(out,"\"state\":\"writing\"")&&s_import.active&&s_import.file,"begin failed: %s",out);
 CHECK(strstr(out,"\"format_id\":3")&&s_import.format==3&&s_import.expected_crc==0xe0ef8a01,"begin omitted transaction ownership fields");
 char temporary[APP_PATH_MAX],destination[APP_PATH_MAX];snprintf(temporary,sizeof(temporary),"%s",s_import.temporary);snprintf(destination,sizeof(destination),"%s",s_import.destination);
 CHECK(!f_rec_start(NULL)&&!f_play_start(NULL,PM_REC,"R0012.mp3"),"audio start accepted an active import");
 char diag[1024];command("wav_info R0009.wav",diag,sizeof(diag));CHECK(strstr(diag,"busy"),"raw read accepted active import");
 import_header(request,2,s_import.token);yin_capture_le32(request+12,1);request[16]=7;submit_import(request,17,out);CHECK(strstr(out,"range")&&!s_import.offset,"out-of-order chunk changed import");
 import_append(request,0,480,out);CHECK(s_import.offset==480&&strstr(out,"\"offset\":480"),"max-sized append failed");
 import_header(request,3,s_import.token);submit_import(request,12,out);CHECK(strstr(out,"incomplete")&&s_import.active,"incomplete finish published file");
 import_append(request,480,160,out);import_header(request,3,s_import.token);submit_import(request,12,out);
 CHECK(strstr(out,"\"state\":\"complete\"")&&!s_import.active&&!s_import.file&&grew_bytes==640,"finish did not publish/account file: %s",out);
 CHECK(strstr(out,"\"format_id\":3")&&strstr(out,"\"expected_crc32\":"),"complete response lost transaction ownership fields");
 FILE *f=fopen(destination,"rb");uint8_t actual[640];CHECK(f&&fread(actual,1,sizeof(actual),f)==sizeof(actual)&&!memcmp(actual,compressed,sizeof(actual)),"published bytes differ");if(f)fclose(f);
 CHECK(access(temporary,F_OK)!=0,"publish left a hidden temporary file");

 scenario="CRC mismatch and aborted import remove only their hidden file";
 import_begin(request,0,out);import_append(request,0,480,out);import_append(request,480,160,out);snprintf(temporary,sizeof(temporary),"%s",s_import.temporary);
 import_header(request,3,s_import.token);submit_import(request,12,out);CHECK(strstr(out,"crc_mismatch")&&!s_import.active&&!s_import.file&&access(temporary,F_OK)!=0,"CRC failure leaked temporary file");
 CHECK(access(destination,F_OK)==0,"CRC failure removed an earlier completed file");
 import_begin(request,0xe0ef8a01,out);snprintf(temporary,sizeof(temporary),"%s",s_import.temporary);import_header(request,5,s_import.token);submit_import(request,12,out);
 CHECK(strstr(out,"aborted")&&!s_import.active&&access(temporary,F_OK)!=0,"abort left a file");

 scenario="RPC timeout owns copied data and status recovers completed request";
 import_header(request,1,3);yin_capture_le32(request+12,640);yin_capture_le32(request+16,0xe0ef8a01);
 int n=app_audio_import_diag(request,20,out,sizeof(out));CHECK(n>0&&strstr(out,"pending")&&s_import.pending,"slow worker did not return pending");
 memset(request,0xa5,sizeof(request));cycle_io();CHECK(s_import.active&&s_import.total==640,"timed-out request retained caller memory");
 import_header(request,4,0);submit_import(request,12,out);CHECK(strstr(out,"writing"),"status did not recover pending begin");
 snprintf(temporary,sizeof(temporary),"%s",s_import.temporary);time_offset+=AUDIO_IMPORT_TIMEOUT_US+1;cycle_io();
 CHECK(!s_import.active&&!s_import.file&&access(temporary,F_OK)!=0,"idle transaction did not expire and clean up");
 import_header(request,4,0);submit_import(request,12,out);CHECK(strstr(out,"expired"),"status lost timeout result");
 CHECK(!s_wav_io_users,"import work leaked IO lease");
}
int main(int argc,char **argv)
{
 fixture(APP_STORE_ROOT "/rec/R0009.wav");fixture(APP_STORE_ROOT "/secret.wav");
 compressed_fixture("R0011.opus");compressed_fixture("R0012.mp3");compressed_fixture("R0013.ogg");
 if(argc>1&&!strcmp(argv[1],"playback-identity")){playback_identity();printf("%s %u checks, %u failures\n",failures?"FAIL":"PASS",checks,failures);return failures?1:0;}
 paths_and_boundaries();rejection_and_errors();local_close();start_vs_read();control_release();generic_diagnostics();record_codec_lifecycle();playback_codec_lifecycle();playback_identity();import_lifecycle();
 printf("%s %u checks, %u failures\n",failures?"FAIL":"PASS",checks,failures);return failures?1:0;
}
