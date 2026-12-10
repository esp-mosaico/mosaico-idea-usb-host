// SPDX-License-Identifier: Apache-2.0
// The implementation under test is extracted verbatim from components/app_audio/app_audio.c.
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXT_RAM_BSS_ATTR
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 1
typedef int esp_err_t;
#include "audio_constants.inc"

typedef struct { int16_t *d; int head, count; } fifo_t;
typedef struct { uint32_t step, pos; int16_t prev; } rs_t;
static struct {
    bool recording, monitoring, tuning, mic_open;
    uint32_t mic_rate;
    uint8_t mic_ch;
    fifo_t mic_fifo;
    rs_t rs_mic;
    float tune_buf[TUNE_N];
    int tune_new, tune_acc, tune_n;
    uint16_t tune_hz10;
    int8_t tune_cents;
    uint8_t tune_note, tune_octave;
    int64_t tune_heard;
} a;
static int16_t fifo_storage[FIFO_N];
static int usb_frames, usb_position, usb_first;
static bool mic_ready, disconnect_read;
static int64_t now_us;
static int forced_note, conversion_faults;
static const char *case_name;
static unsigned assertions, failed, cases;

#define CHECK(condition, ...) do { \
    assertions++; \
    if (!(condition)) { \
        failed++; fprintf(stderr, "FAIL %s: ", case_name); \
        fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); return; \
    } \
} while (0)

static int64_t esp_timer_get_time(void) { return now_us; }
static bool usb_mic_ready(void) { return mic_ready; }
static esp_err_t usbh_mic_read(int16_t *raw, size_t cap, size_t *got, uint32_t wait_ms)
{
    (void)wait_ms;
    if (disconnect_read) { *got=0; return ESP_ERR_INVALID_STATE; }
    int frames=(int)(cap/2/a.mic_ch);
    if (frames > usb_frames-usb_position) frames=usb_frames-usb_position;
    for (int i=0;i<frames;i++) {
        int16_t sample=(int16_t)(usb_first+usb_position+i);
        for (int ch=0;ch<a.mic_ch;ch++) raw[i*a.mic_ch+ch]=sample;
    }
    usb_position+=frames;
    *got=(size_t)frames*2*a.mic_ch;
    return ESP_OK;
}

static long checked_lroundf(float x)
{
    if (forced_note) { conversion_faults++; return forced_note; }
    return lroundf(x);
}
// Explicit fault injection covers the otherwise unreachable invalid-MIDI guard.
// Normal pure-tone/noise/silence cases call the platform's real lroundf.
/* The numerical capture tests model the normal, unarmed diagnostic path.
 * The separate YIN diagnostic native test checks its real state machine. */
static bool yin_capture_begin(void) { return false; }
static void yin_capture_finish(bool captured, bool accepted, int64_t now)
{ (void)captured; (void)accepted; (void)now; }
#define lroundf checked_lroundf
#include "audio_functions.inc"
#undef lroundf
#include "audio_read_bridge.inc"

static void reset(void)
{
    memset(&a,0,sizeof(a));
    memset(fifo_storage,0,sizeof(fifo_storage));
    a.mic_fifo.d=fifo_storage;
    a.mic_rate=RATE; a.mic_ch=2; a.mic_open=true;
    rs_init(&a.rs_mic,RATE,RATE);
    usb_frames=usb_position=0; usb_first=1;
    mic_ready=true; disconnect_read=false;
    forced_note=conversion_faults=0;
    now_us=1000000;
}

static void start_case(const char *name)
{
    case_name=name; cases++; reset();
}

static void ramp_roles(void)
{
    const struct { const char *name; bool rec,mon,tune; } roles[]={
        {"record-only preserves PCM",true,false,false},
        {"tuner-only preserves PCM",false,false,true},
        {"monitor+record preserves PCM",true,true,false},
        {"monitor+tuner preserves PCM",false,true,true},
        {"record+tuner preserves PCM",true,false,true},
        {"all consumers preserve PCM",true,true,true},
        {"monitor-only trims latency",false,true,false},
        {"no consumer does not discard",false,false,false},
    };
    for (size_t role=0;role<sizeof(roles)/sizeof(roles[0]);role++) {
        start_case(roles[role].name);
        a.recording=roles[role].rec; a.monitoring=roles[role].mon; a.tuning=roles[role].tune;
        usb_frames=3*FRAME;
        bool trim=a.monitoring && !a.recording && !a.tuning;
        int chunks=trim ? 1 : 3;
        bool passed=true;
        for (int block=0;block<chunks;block++) {
            int16_t output[FRAME];
            audio_test_read_usb(output);
            for (int i=0;i<FRAME;i++) {
                assertions++;
                int expected=(trim?2*FRAME:block*FRAME)+i;
                if (output[i]!=expected) {
                    failed++; passed=false;
                    fprintf(stderr,"FAIL %s: PCM index %d expected %d got %d\n",case_name,block*FRAME+i,expected,output[i]);
                    break;
                }
            }
            if (!passed) break;
        }
        if (passed && a.mic_fifo.count!=0) {
            failed++; fprintf(stderr,"FAIL %s: leftover FIFO %d\n",case_name,a.mic_fifo.count);
        }
    }
}

static void solver_stall_sequence(void)
{
    start_case("record+tuner 17ms stall preserves actual sample order");
    a.recording=a.tuning=true;
    int16_t pending[FRAME];
    for (int i=0;i<FRAME;i++) pending[i]=(int16_t)i;
    fifo_put(&a.mic_fifo,pending,FRAME);
    // A queued frame plus 17 ms received while YIN computes: 27 ms total.
    a.rs_mic.prev=FRAME;
    usb_first=FRAME+1;
    usb_frames=17*RATE/1000;
    const int total=FRAME+17*RATE/1000;
    int consumed=0;
    while (consumed<total) {
        int16_t output[FRAME]; audio_test_read_usb(output);
        for (int i=0;i<FRAME;i++) {
            int expected=consumed<total ? consumed : 0;
            CHECK(output[i]==expected,"sample %d expected %d got %d",consumed,expected,output[i]);
            consumed++;
        }
    }
    CHECK(a.mic_fifo.count==0,"FIFO not drained");
}

static void fifo_wrap_continuity(void)
{
    start_case("record repeated reads preserve ring-buffer wrap sample sequence");
    a.recording=true;
    int expected=0;
    for (int block=0;block<32;block++) {
        // Three incoming blocks every third call emulate a bounded burst.
        if (block%3==0) { usb_frames=3*FRAME; usb_position=0; usb_first=expected+1; }
        int16_t output[FRAME]; audio_test_read_usb(output);
        for (int i=0;i<FRAME;i++,expected++)
            CHECK(output[i]==expected,"sample %d expected %d got %d",expected,expected,output[i]);
    }
}

static void monitor_boundary(void)
{
    start_case("monitor keeps historical two-frame boundary");
    a.monitoring=true; usb_frames=2*FRAME;
    int16_t output[FRAME]; audio_test_read_usb(output);
    for (int i=0;i<FRAME;i++) CHECK(output[i]==i,"expected %d got %d",i,output[i]);
    CHECK(a.mic_fifo.count==FRAME,"expected one queued frame got %d",a.mic_fifo.count);
}

static void short_and_disconnect(void)
{
    start_case("short USB read pads only missing tail");
    a.recording=true; usb_frames=FRAME/2;
    int16_t output[FRAME]; audio_test_read_usb(output);
    for (int i=0;i<FRAME;i++) CHECK(output[i]==(i<FRAME/2?i:0),"sample %d got %d",i,output[i]);
    CHECK(a.mic_fifo.count==0,"short read left data");
    start_case("USB disconnect preserves already queued PCM");
    a.recording=true;
    for (int i=0;i<FRAME;i++) output[i]=(int16_t)(i+123);
    fifo_put(&a.mic_fifo,output,FRAME); disconnect_read=true;
    audio_test_read_usb(output);
    for (int i=0;i<FRAME;i++) CHECK(output[i]==i+123,"sample %d got %d",i,output[i]);
    CHECK(!a.mic_open,"disconnect not reflected in stream state");
}

static void tone_buffer(float hz,float amplitude)
{
    for (int i=0;i<TUNE_N;i++)
        a.tune_buf[i]=amplitude*sinf(6.2831853071795864769f*hz*i/REC_RATE+.37f);
}

static uint32_t random_state=0x13579bdf;
static float noise(void)
{
    random_state^=random_state<<13; random_state^=random_state>>17; random_state^=random_state<<5;
    return ((int32_t)(random_state>>16)-32768)/32768.f;
}

static void noise_buffer(void)
{
    random_state=0x13579bdf;
    for (int i=0;i<TUNE_N;i++) a.tune_buf[i]=noise()*.3f;
}

static void pure_tones(void)
{
    const float notes[]={82.40689f,110.f,220.f,440.f,659.2551f,880.f};
    const float levels[]={.03f,.3f};
    char label[100];
    for (size_t i=0;i<sizeof(notes)/sizeof(notes[0]);i++) {
        for (size_t level=0;level<sizeof(levels)/sizeof(levels[0]);level++) {
            snprintf(label,sizeof(label),"pure %.3fHz amplitude %.2f",(double)notes[i],(double)levels[level]);
            start_case(label); tone_buffer(notes[i],levels[level]); tune_detect();
            float detected=a.tune_hz10/10.f;
            CHECK(fabsf(detected-notes[i])<notes[i]*.007f,"pitch %.1f expected %.3f",(double)detected,(double)notes[i]);
            CHECK(a.tune_heard==now_us,"valid candidate did not refresh timestamp");
        }
    }
}

static void expiration(bool high_energy)
{
    start_case(high_energy?"high-energy unpitched noise expires old pitch":"silence expires old pitch");
    tone_buffer(440.f,.1f); tune_detect();
    CHECK(a.tune_hz10>4390 && a.tune_hz10<4410,"pitch seed not A4");
    int64_t heard=a.tune_heard;
    if (high_energy) noise_buffer(); else memset(a.tune_buf,0,sizeof(a.tune_buf));
    now_us=heard+TUNE_SILENT_US-1; tune_detect();
    CHECK(a.tune_hz10!=0,"pitch expired before hold interval");
    CHECK(a.tune_heard==heard,"rejected signal refreshed last valid pitch");
    now_us=heard+TUNE_SILENT_US; tune_detect();
    CHECK(a.tune_hz10!=0,"historical strict timeout boundary changed");
    now_us=heard+TUNE_SILENT_US+1; tune_detect();
    CHECK(a.tune_hz10==0,"stale pitch remained %.1fHz after timeout",a.tune_hz10/10.0);
    CHECK(a.tune_heard==heard,"expiration changed last-valid timestamp");
    tone_buffer(220.f,.1f); now_us+=1000; tune_detect();
    CHECK(a.tune_hz10>2190 && a.tune_hz10<2210,"fresh A3 did not replace expired pitch");
    CHECK(a.tune_heard==now_us,"fresh A3 did not refresh timestamp");
}

static void invalid_note_guard(int note)
{
    start_case(note<12?"invalid low-note conversion expires old pitch":"invalid high-note conversion expires old pitch");
    tone_buffer(440.f,.1f); tune_detect();
    int64_t heard=a.tune_heard;
    forced_note=note;
    now_us=heard+TUNE_SILENT_US-1; tune_detect();
    CHECK(conversion_faults==1,"invalid-note guard fault not reached");
    CHECK(a.tune_hz10!=0,"guard expired pitch too early");
    CHECK(a.tune_heard==heard,"invalid note refreshed timestamp");
    now_us=heard+TUNE_SILENT_US+1; tune_detect();
    CHECK(conversion_faults==2,"second invalid-note guard fault not reached");
    CHECK(a.tune_hz10==0,"stale pitch survived invalid MIDI note");
}

static void feed_pipeline(void)
{
    start_case("real 48kHz decimator+YIN acquires A4 and expires sustained noise");
    int phase=0;
    for (int frame=0;frame<40;frame++) {
        int16_t input[FRAME];
        for (int i=0;i<FRAME;i++,phase++) input[i]=(int16_t)(10000.f*sinf(6.2831853071795864769f*440.f*phase/RATE));
        now_us+=FRAME_US; tune_feed(input);
    }
    CHECK(a.tune_hz10>4390 && a.tune_hz10<4410,"decimated A4 pitch %.1f",a.tune_hz10/10.0);
    CHECK(a.tune_note==9 && a.tune_octave==4,"decimated A4 note=%u octave=%u",a.tune_note,a.tune_octave);
    int64_t last_valid=a.tune_heard;
    random_state=0x2468ace0;
    for (int frame=0;frame<90;frame++) {
        int16_t input[FRAME];
        for (int i=0;i<FRAME;i++) input[i]=(int16_t)(noise()*12000.f);
        now_us+=FRAME_US; tune_feed(input);
    }
    CHECK(now_us-last_valid>TUNE_SILENT_US,"noise sequence did not span timeout");
    CHECK(a.tune_hz10==0,"continuous high-energy noise retained stale %.1fHz",a.tune_hz10/10.0);
}

int main(void)
{
    ramp_roles(); solver_stall_sequence(); fifo_wrap_continuity(); monitor_boundary();
    short_and_disconnect(); pure_tones(); expiration(false); expiration(true);
    invalid_note_guard(11); invalid_note_guard(121); feed_pipeline();
    printf("%s %u native cases, %u assertions, %u failures\n",failed?"FAIL":"PASS",cases,assertions,failed);
    return failed?1:0;
}
