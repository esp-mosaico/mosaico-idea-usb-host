#!/usr/bin/env python3
"""Actual diagnostic+detector functions: coherent reads, bounds and old-seq controls."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
ROOT=Path(__file__).resolve().parents[2];OUT=ROOT/'build-test/yin-capture'
CC=shlex.split(os.environ.get('CC') or ('/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists() else shutil.which('clang') or 'cc'))
spec=importlib.util.spec_from_file_location('dsp_test',ROOT/'tools/tests/test_audio_capture_tuner.py')
helper=importlib.util.module_from_spec(spec);spec.loader.exec_module(helper)


def run(name,source,expected=None):
 directory=OUT/name;directory.mkdir(parents=True,exist_ok=True)
 constants=[]
 for key in ['REC_RATE','TUNE_N','TUNE_W','TUNE_TAU_MIN','TUNE_TAU_MAX','TUNE_SILENT_US']:
  constants.append(re.search(r'^#define '+key+r'\s+[^\n]+$',source,re.M)[0])
 (directory/'yin_constants.inc').write_text('\n'.join(constants)+'\n')
 start=source.index('#define YIN_CAPTURE_SAMPLES');end=source.index('static yin_pitch_t yin_pitch_now',start)
 (directory/'yin_state.inc').write_text(source[start:end])
 funcs=source[end:source.index('/* ---- recorder and player files',end)]
 funcs=funcs[:funcs.index('static void tune_feed(')]
 # Scheduling hooks only: pause after entering READING or WRITING. The real
 # CAS, seq/bounds checks, copies, metadata and detector execute unchanged.
 funcs=funcs.replace('    uint8_t *response = (uint8_t *)out;','    native_capture_pause(1);\n    uint8_t *response = (uint8_t *)out;',1)
 funcs=funcs.replace('    s_yin_capture.meta.seq =','    native_capture_pause(2);\n    s_yin_capture.meta.seq =',1)
 (directory/'yin_functions.inc').write_text(funcs)
 binary=directory/'yin-capture-test'
 sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if sys.platform=='darwin' else []
 cmd=[*CC,'-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-pthread',
      '-fno-omit-frame-pointer','-fsanitize=address,undefined',*sdk,'-I',str(directory),
      str(ROOT/'tools/tests/yin_capture_test.c'),'-o',str(binary)]
 compile_result=subprocess.run(cmd,capture_output=True,text=True);(directory/'compile.log').write_text(compile_result.stdout+compile_result.stderr)
 if compile_result.returncode:raise RuntimeError(compile_result.stderr)
 result=subprocess.run([str(binary)],capture_output=True,text=True,timeout=15);log=result.stdout+result.stderr;(directory/'run.log').write_text(log)
 if expected:
  if not result.returncode or expected not in log:raise AssertionError(name+': negative control did not fail: '+log)
 elif result.returncode:raise AssertionError(name+': '+log)
 print(name+': '+log.strip())
 return {'variant':name,'status':'PASS','negative_control':bool(expected),'source_sha256':hashlib.sha256(source.encode()).hexdigest(),'log':str(directory/'run.log')}


def main():
 OUT.mkdir(parents=True,exist_ok=True);source=(ROOT/'components/app_audio/app_audio.c').read_text()
 results=[run('fixed',source)]
 old_seq=source.replace('if (seq != s_yin_capture.meta.seq)', 'if (false && seq != s_yin_capture.meta.seq)',1)
 results.append(run('ignore-old-sequence',old_seq,'old sequence served newer bytes'))
 old_read=source.replace('unsigned expected = YIN_CAPTURE_READY;\n    if (!atomic_compare_exchange_strong_explicit(&s_yin_capture_state, &expected, YIN_CAPTURE_READING,',
                         'unsigned expected = atomic_load(&s_yin_capture_state);\n    if (!atomic_compare_exchange_strong_explicit(&s_yin_capture_state, &expected, YIN_CAPTURE_READING,',1)
 results.append(run('read-in-progress-snapshot',old_read,'read accepted WRITING data'))
 bad_bound=source.replace('offset > YIN_CAPTURE_BYTES || bytes > YIN_CAPTURE_BYTES - offset','offset > YIN_CAPTURE_BYTES',1)
 results.append(run('remove-window-tail-bound',bad_bound,'AddressSanitizer'))
 (OUT/'checks.json').write_text(json.dumps(results,indent=2)+'\n')
 print('Logs:',OUT)

if __name__=='__main__':main()
