#!/usr/bin/env python3
"""Actual synth/LUT safe32 boundary and spur gates; no hardware or IDF build."""
from pathlib import Path
import hashlib,importlib.util,json,os,re,shlex,shutil,subprocess,sys
ROOT=Path(__file__).resolve().parents[2];OUT=ROOT/'build-test/sine-interpolation'
CC=shlex.split(os.environ.get('CC') or ('/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists() else shutil.which('clang') or 'cc'))
spec=importlib.util.spec_from_file_location('actual',ROOT/'tools/tests/test_audio_capture_tuner.py');helper=importlib.util.module_from_spec(spec);spec.loader.exec_module(helper)

def run(name,source,old,expected=None):
 d=OUT/name;d.mkdir(parents=True,exist_ok=True)
 types=source[source.index('typedef enum { V_OFF'):source.index('static struct {',source.index('typedef enum { V_OFF'))]
 (d/'sine_types.inc').write_text(types)
 names=['static uint32_t note_inc(','static void synth_event(','static int32_t osc(','static float env_step(','static bool synth_mix(']
 (d/'sine_functions.inc').write_text('\n'.join(helper.function(source,n) for n in names))
 (d/'baseline_osc.inc').write_text(helper.function(old,'static int32_t osc(').replace('static int32_t osc(','static int32_t baseline_osc(',1))
 harness=(ROOT/'tools/tests/sine_interp_test.c').read_text()
 lut=re.search(r'    for \(int i = 0; i < 256; i\+\+\) \{\n        a.sine\[i\] =[^\n]+\n    \}',source)[0]
 (d/'test.c').write_text(harness.replace(' LUT_INIT',lut))
 sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if sys.platform=='darwin' else [];binary=d/'sine-test';raw=d/'note69.s16le'
 cmd=[*CC,'-std=gnu11','-O1','-g','-Wall','-Wextra','-Werror','-fno-omit-frame-pointer','-fsanitize=address,undefined','-fno-sanitize-recover=undefined',*sdk,'-I',str(d),str(d/'test.c'),'-o',str(binary)]
 c=subprocess.run(cmd,capture_output=True,text=True);(d/'compile.log').write_text(c.stdout+c.stderr)
 if c.returncode:raise RuntimeError(c.stderr)
 r=subprocess.run([str(binary),str(raw)],capture_output=True,text=True,timeout=30);log=r.stdout+r.stderr;(d/'run.log').write_text(log)
 if expected:
  if not r.returncode or expected not in log:raise AssertionError(name+' did not fail as intended '+log[-2000:])
 elif r.returncode:raise AssertionError(log[-3000:])
 print(name+': '+log.splitlines()[-1]);return {'variant':name,'status':'PASS','negative_control':bool(expected),'source_sha256':hashlib.sha256(source.encode()).hexdigest(),'raw':str(raw),'log':str(d/'run.log')}

def components(path):
 import numpy as np
 x=np.fromfile(path,'<i2')[24000:456000].astype(float);t=np.arange(len(x))/48000;w=np.hanning(len(x));x-=np.sum(x*w)/w.sum()
 a={str(f):float(2*abs(np.sum(x*w*np.exp(-2j*np.pi*f*t)))/w.sum()) for f in (440.,1480.,2360.,2200.)}
 return a

def floor_lookup(source):
 osc=helper.function(source,'static int32_t osc(')
 return source.replace(osc,osc[:osc.index('    default: {')]+'    default:\n        return a.sine[phase >> 24];\n    }\n}\n',1)

def main():
 source=(ROOT/'components/app_audio/app_audio.c').read_text();floor=floor_lookup(source)
 results=[run('fixed',source,floor),run('baseline-floor',floor,floor,'sine interpolation boundary')]
 bad=source.replace('a.sine[(uint8_t)(i + 1u)]','a.sine[i + 1u]',1);results.append(run('no-index-wrap',bad,floor,'AddressSanitizer'))
 bad=source.replace('(int32_t)((phase >> 8) & 0xffffu)','(int32_t)(phase & 0xffffffu)',1);results.append(run('unsafe-full-fraction',bad,floor,'runtime error'))
 bad=source.replace('return phase < 0x80000000u ? 12000 : -12000;','return phase < 0x80000000u ? 12001 : -12000;',1);results.append(run('non-sine-regression',bad,floor,'non-sine waveform changed'))
 fixed=components(OUT/'fixed/note69.s16le');baseline=components(OUT/'baseline-floor/note69.s16le')
 assert fixed['1480.0']<.05 and fixed['2360.0']<.07,(fixed,baseline)
 assert baseline['1480.0']>3 and baseline['2360.0']>3,baseline
 assert abs(fixed['440.0']/baseline['440.0']-1)<.001,(fixed,baseline)
 import math
 report={'status':'PASS','native_checks':results,'components_peak_counts':{'fixed':fixed,'baseline':baseline},'spur_delta_dB':{f:20*math.log10(fixed[f]/baseline[f]) for f in fixed},'baseline':'floor LUT lookup derived from the current osc(); the tone branch still uses that lookup'}
 (OUT/'checks.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report['components_peak_counts'],indent=2));print(report['spur_delta_dB'])
if __name__=='__main__':main()
