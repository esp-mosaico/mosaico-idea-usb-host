#!/usr/bin/env python3
"""Compile actual app_audio capture/YIN functions; preserve failing old controls.

Runs entirely offline. No IDF build, hardware, Gateway, RPC or UI access.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[2]
OUT=ROOT/'build-test/audio-capture-tuner'
FUNCTIONS=['static void fifo_put(', 'static int fifo_get(', 'static void fifo_drop(',
           'static void rs_init(', 'static int rs_run(', 'static int mic_pull(',
           'static void read_usb(', 'static void tune_detect(', 'static void tune_feed(']
CONSTANTS=['RATE','FRAME','FRAME_US','REC_RATE','REC_DECIM','FIFO_N','TUNE_N','TUNE_W',
           'TUNE_TAU_MIN','TUNE_TAU_MAX','TUNE_SILENT_US','MIC_READ_MAX']


def function(source, signature):
    start=source.index(signature)
    opening=source.index('{',start)
    depth=1
    # These selected functions contain no string/comment brace literals.
    for end in range(opening+1,len(source)):
        depth+=(source[end]=='{')-(source[end]=='}')
        if depth==0:return source[start:end+1]+'\n'
    raise ValueError('Unterminated function: '+signature)


def compile_run(name, source, expected_failures=None):
    directory=OUT/name;directory.mkdir(parents=True,exist_ok=True)
    pieces=[function(source,signature) for signature in FUNCTIONS]
    (directory/'audio_functions.inc').write_text('\n'.join(pieces))
    constants=[]
    for name_ in CONSTANTS:
        match=re.search(r'^#define '+name_+ r'\s+[^\n]+$',source,re.M)
        if not match:raise ValueError('Missing production constant '+name_)
        constants.append(match[0])
    (directory/'audio_constants.inc').write_text('\n'.join(constants)+'\n')
    read=function(source,'static void read_usb(')
    if 'bool discard_mic_backlog' in read:
        # Execute the real lock-snapshot policy statement and real read call;
        # the test does not keep its own implementation of role eligibility.
        task=function(source,'static void audio_task(')
        policy=re.search(r'\bbool discard_mic_backlog\s*=[^;]+;',task)
        call=re.search(r'\bread_usb\(in,\s*discard_mic_backlog\);',task)
        if not policy or not call:raise ValueError('Missing production read_usb snapshot/call')
        bridge='static void audio_test_read_usb(int16_t *out) { int16_t *in=out; '+policy[0]+' '+call[0]+' }\n'
    else:
        bridge='static void audio_test_read_usb(int16_t *out) { read_usb(out); }\n'
    (directory/'audio_read_bridge.inc').write_text(bridge)
    cc=shlex.split(os.environ.get('CC') or ('/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists() else shutil.which('clang') or 'cc'))
    flags=['-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-fno-omit-frame-pointer','-fsanitize=address,undefined']
    if sys.platform=='darwin':flags+=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()]
    binary=directory/'audio-capture-tuner-test'
    compile_result=subprocess.run([*cc,*flags,'-I',str(directory),str(ROOT/'tools/tests/audio_capture_tuner_test.c'),'-o',str(binary)],capture_output=True,text=True)
    (directory/'compile.log').write_text(compile_result.stdout+compile_result.stderr)
    if compile_result.returncode:raise RuntimeError(compile_result.stderr[-4000:])
    run=subprocess.run([str(binary)],capture_output=True,text=True)
    output=run.stdout+run.stderr;(directory/'run.log').write_text(output)
    if expected_failures:
        if not run.returncode or any(marker not in output for marker in expected_failures):
            raise AssertionError('Negative control did not expose the expected defect: '+output)
    elif run.returncode:
        raise AssertionError(name+' failed: '+output)
    print(name+': '+output.strip())
    return {'name':name,'returncode':run.returncode,'source_sha256':hashlib.sha256(source.encode()).hexdigest(),
            'negative_control':bool(expected_failures),'log':str(directory/'run.log'),'status':'PASS'}


def replace_once(source, before, after):
    if source.count(before)!=1:
        raise ValueError('Production negative-control anchor changed: '+before)
    return source.replace(before,after,1)


def negative_controls(source):
    unconditional=replace_once(source,
        'if (discard_mic_backlog && a.mic_fifo.count > 2 * FRAME)',
        'if (a.mic_fifo.count > 2 * FRAME)')
    unconditional=replace_once(unconditional,
        'static void read_usb(int16_t *out, bool discard_mic_backlog)\n{',
        'static void read_usb(int16_t *out, bool discard_mic_backlog)\n{\n    (void)discard_mic_backlog;')
    mixed=replace_once(source,
        'bool discard_mic_backlog = a.monitoring && !a.recording && !a.tuning;',
        'bool discard_mic_backlog = a.monitoring;')
    expiry=('    if (now - a.tune_heard > TUNE_SILENT_US) {\n'
            '        a.tune_hz10 = 0;\n    }\n')
    stale=replace_once(source,expiry,'')
    quiet='    if (energy / TUNE_W < 1e-4f) { /* below about -40 dBFS */\n'
    stale=replace_once(stale,quiet,quiet+''.join('    '+line+'\n' for line in expiry.splitlines()))
    return [('old-unconditional-drop',unconditional,
             ['FAIL record-only preserves PCM:','FAIL record+tuner 17ms stall preserves actual sample order:']),
            ('mixed-monitor-drop',mixed,
             ['FAIL monitor+record preserves PCM:','FAIL monitor+tuner preserves PCM:']),
            ('old-quiet-only-expiry',stale,
             ['FAIL high-energy unpitched noise expires old pitch:',
              'FAIL invalid high-note conversion expires old pitch:',
              'FAIL real 48kHz decimator+YIN acquires A4 and expires sustained noise:'])]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--legacy-baseline',action='store_true',help='Require both original-code failures before changing source')
    parser.add_argument('--source',type=Path,default=ROOT/'components/app_audio/app_audio.c',help='Explicit source path, for a saved old-code control')
    args=parser.parse_args()
    source=args.source.read_text()
    OUT.mkdir(parents=True,exist_ok=True)
    if args.legacy_baseline:
        result=compile_run('legacy-baseline',source,
                 ['FAIL record-only preserves PCM:','FAIL high-energy unpitched noise expires old pitch:',
                  'FAIL record+tuner 17ms stall preserves actual sample order:'])
    else:
        result=[compile_run('fixed',source)]
        result.extend(compile_run(name,variant,markers) for name,variant,markers in negative_controls(source))
    (OUT/('legacy-proof.json' if args.legacy_baseline else 'checks.json')).write_text(json.dumps(result,indent=2)+'\n')
    print('Logs: '+str(OUT))

if __name__=='__main__':main()
