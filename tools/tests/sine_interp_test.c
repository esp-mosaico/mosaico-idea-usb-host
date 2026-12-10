// SPDX-License-Identifier: Apache-2.0
// Execute actual production oscillator/synth, compare unchanged non-sine paths.
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RATE 48000
#define FRAME 480
#define VOICES 8
typedef enum {PW_SINE=0,PW_SQUARE,PW_SAW,PW_TRIANGLE,PW__COUNT}app_wave_t;
#include "sine_types.inc"
static struct {voice_t v[VOICES];uint8_t wave;voice_t tone;int32_t tone_left;int16_t sine[256];}a;
#include "sine_functions.inc"
#include "baseline_osc.inc"
static unsigned checks,failures;
#define CHECK(c,...) do{checks++;if(!(c)){failures++;fprintf(stderr,"FAIL ");fprintf(stderr,__VA_ARGS__);fputc('\n',stderr);}}while(0)
static int64_t floor_div65536(int64_t n){return n>=0?n/65536:-((-n+65535)/65536);}
static void check_interpolation(void)
{
 int max_delta=0;int64_t max_product=0;a.wave=PW_SINE;
 const unsigned fractions[]={0,1,32768,65535};
 for(unsigned i=0;i<256;i++){
  int first=a.sine[i],delta=(int)a.sine[(uint8_t)(i+1)]-first;if(abs(delta)>max_delta)max_delta=abs(delta);
  for(unsigned f=0;f<4;f++){
   unsigned fraction=fractions[f];uint32_t phase=((uint32_t)i<<24)|((uint32_t)fraction<<8)|0xff;
   int64_t product=(int64_t)delta*fraction;if(llabs(product)>max_product)max_product=llabs(product);
   int expected=first+(int)floor_div65536(product);int actual=osc(a.wave,phase);
   CHECK(actual==expected,"sine interpolation boundary index%u frac%u expected%d actual%d",i,fraction,expected,actual);
   CHECK(actual>=fmin(first,first+delta)&&actual<=fmax(first,first+delta),"sine interpolation overshoot");
  }
 }
 CHECK(osc(PW_SINE,UINT32_MAX)==-1,"sine interpolation uint8 wrap");
 CHECK(max_delta==343&&max_product==22478505&&max_product<=INT32_MAX,"safe32 delta*frac bound: %d / %lld",max_delta,(long long)max_product);
 uint32_t state=0x12345678;
 for(unsigned wave=PW_SQUARE;wave<PW__COUNT;wave++)for(unsigned i=0;i<2048;i++){
  state=state*1664525u+1013904223u;CHECK(osc(wave,state)==baseline_osc(wave,state),"non-sine waveform changed wave%u phase%u",wave,state);
 }
}
int main(int argc,char **argv)
{
 if(argc!=2)return 2;
 LUT_INIT
 check_interpolation();
 memset(a.v,0,sizeof(a.v));a.wave=PW_SINE;a.v[0].phase=0x12345678;
 note_ev_t e={.note=69,.vel=127,.on=true};synth_event(&e);
 CHECK(a.v[0].inc==39370533,"note69 frequency increment changed");
 FILE *f=fopen(argv[1],"wb");if(!f)return 3;unsigned steady_peak=0;
 for(unsigned frame=0;frame<1000;frame++){
  int32_t mix[FRAME]={0};CHECK(synth_mix(mix),"sine synth unexpectedly stopped");int16_t out[FRAME];
  for(unsigned i=0;i<FRAME;i++){CHECK(mix[i]>=INT16_MIN&&mix[i]<=INT16_MAX,"sine synth clipping");out[i]=(int16_t)mix[i];if(frame>=50&&(unsigned)abs(out[i])>steady_peak)steady_peak=(unsigned)abs(out[i]);}
  if(fwrite(out,sizeof(*out),FRAME,f)!=FRAME)return 4;
 }
 fclose(f);
 CHECK(steady_peak==2940,"steady peak/gain changed: %u",steady_peak);
 CHECK(fabsf(a.v[0].env-.6f)<1e-6f&&a.v[0].vel==1.f,"envelope/velocity changed");
 CHECK(a.v[0].phase==(uint32_t)(0x12345678u+(uint64_t)39370533u*480000u),"phase trajectory changed");
 printf("%s %u checks, %u failures; inc%u peak%u env%.9g gain%.9g\n",failures?"FAIL":"PASS",checks,failures,a.v[0].inc,steady_peak,(double)a.v[0].env,(double)(a.v[0].env*a.v[0].vel*.35f));return failures?1:0;
}
