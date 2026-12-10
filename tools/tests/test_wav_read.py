#!/usr/bin/env python3
"""Actual idle WAV RPC+IO lifecycle native checks and semantic negative controls."""
from pathlib import Path
import argparse,hashlib,importlib.util,json,os,re,shlex,shutil,subprocess,sys,tempfile
ROOT=Path(__file__).resolve().parents[2];OUT=None;CASE='all'
CC=shlex.split(os.environ.get('CC') or ('/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists() else shutil.which('clang') or 'cc'))
spec=importlib.util.spec_from_file_location('helper',ROOT/'tools/tests/test_audio_capture_tuner.py');helper=importlib.util.module_from_spec(spec);spec.loader.exec_module(helper)
FUNCTIONS=['static void wav_io_enter(', 'static void wav_io_leave(', 'static int yin_capture_error(', 'static bool yin_capture_uint(', 'static void yin_capture_le32(',
 'static void rs_init(', 'static void rec_io_error(', 'static void rec_drain(', 'static void rec_finish(', 'static void play_fclose(', 'static void play_close(',
 'static bool file_engine_idle(', 'static uint32_t import_le32(', 'static uint32_t import_crc32(', 'static void import_discard(', 'static void import_reply(', 'static const char *import_request(',
 'static void import_work(', 'int app_audio_import_diag(',
 'static void play_open_next(', 'static void io_task(', 'static FILE *wav_open(', 'static bool wav_diag_name(', 'static int file_diag(',
 'int app_audio_wav_diag(', 'int app_audio_file_diag(', 'static void play_flush(', 'static void play_hand_over(', 'static void wake(',
 'static bool f_rec_start(', 'static void f_rec_stop(', 'static bool f_play_start(', 'static void f_play_stop(']

def run(name,source,expected=None):
 d=OUT/name;d.mkdir(parents=True,exist_ok=True);fixture=d/'fixture';(fixture/'rec').mkdir(parents=True,exist_ok=True)
 playing_capacity=re.search(r'^\s*char playing_name\[([^\]]+)\];',source,re.M)[1]
 (d/'fixture_paths.inc').write_text('#define APP_STORE_ROOT '+json.dumps(str(fixture))+'\n#define USBH_DRIVE_PATH '+json.dumps(str(fixture/'drive'))+'\n#define NATIVE_PLAYING_NAME_CAP '+playing_capacity+'\n')
 (d/'esp_err.h').write_text('typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n#define ESP_ERR_INVALID_SIZE 0x104\n#define ESP_ERR_INVALID_STATE 0x103\n')
 store=(ROOT/'components/app_store/app_store.c').read_text()
 constants='\n'.join(re.search(r'^#define '+key+r'\s+[^\n]+$',source,re.M)[0] for key in ('WAV_DIAG_LEASE','WAV_DIAG_HEADER','WAV_DIAG_REPLY_MAX','WAV_DIAG_CHUNK_MAX'))
 import_state=source[source.index('#define AUDIO_IMPORT_REQUEST_MAX'):source.index('EXT_RAM_BSS_ATTR static audio_import_t s_import;')+len('EXT_RAM_BSS_ATTR static audio_import_t s_import;')]
 funcs=constants+'\nstatic atomic_uint s_wav_io_users;\n'+import_state+'\n'+helper.function(store,'void app_store_path(')+'\n'+'\n'.join(helper.function(source,name) for name in FUNCTIONS)
 (d/'wav_functions.inc').write_text(funcs)
 sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if sys.platform=='darwin' else [];binary=d/'wav-read-test'
 cmd=[*CC,'-std=gnu11','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-parameter','-pthread','-fno-omit-frame-pointer','-fsanitize=address,undefined',*sdk,'-I',str(d),'-I',str(ROOT/'components/app_audio_codec/include'),'-I',str(ROOT/'components/app_types/include'),str(ROOT/'tools/tests/wav_read_test.c'),'-o',str(binary)]
 c=subprocess.run(cmd,capture_output=True,text=True);(d/'compile.log').write_text(c.stdout+c.stderr)
 if c.returncode:raise RuntimeError(c.stderr)
 r=subprocess.run([str(binary),CASE],capture_output=True,text=True,timeout=20);log=r.stdout+r.stderr;(d/'run.log').write_text(log)
 if expected:
  if not r.returncode or expected not in log:raise AssertionError('Negative control did not fail as intended: '+name+'\n'+log)
 elif r.returncode:raise AssertionError(name+'\n'+log)
 print(name+': '+log.strip())
 return {'variant':name,'status':'PASS','negative_control':bool(expected),'source_sha256':hashlib.sha256(source.encode()).hexdigest(),'log':str(d/'run.log')}

def checks():
 source=(ROOT/'components/app_audio/app_audio.c').read_text();results=[run('fixed',source)]
 if CASE=='playback-identity':
  anchor='snprintf(a.playing_name, sizeof(a.playing_name), "%s", name);'
  assert source.count(anchor)==1
  results.append(run('basename-identity',source.replace(anchor,'snprintf(a.playing_name, sizeof(a.playing_name), "%s", base);',1),'drive playback lost relative identity'))
  print('PASS: playback identity and semantic negative control; temporary outputs cleaned')
  return
 anchor='if (!atomic_compare_exchange_strong_explicit(&s_wav_io_users, &expected, WAV_DIAG_LEASE,'
 assert source.count(anchor)==1
 results.append(run('ignore-inflight-lease',source.replace(anchor,'if (false && !atomic_compare_exchange_strong_explicit(&s_wav_io_users, &expected, WAV_DIAG_LEASE,',1),'in-flight local close served a file'))
 results.append(run('short-read-success',source.replace('fread(response + WAV_DIAG_HEADER, 1, bytes, f) != bytes','fread(response + WAV_DIAG_HEADER, 1, bytes, f) > bytes',1),'short read declared a successful chunk'))
 results.append(run('ignore-basename-check',source.replace("if (!((c >= 'A'", "if (false && !((c >= 'A'",1),'invalid path accepted'))
 anchor='    wav_io_enter();\n    uint32_t total, free_kb;';assert source.count(anchor)==1
 wrong=source.replace(anchor,'    xSemaphoreTake(a.lock, portMAX_DELAY);\n    wav_io_enter();\n    xSemaphoreGive(a.lock);\n    uint32_t total, free_kb;',1)
 results.append(run('wrong-start-lock-order',wrong,'WAIT_TIMEOUT start must wait on gate before lock'))
 print('PASS: audio IO, WAV1/AUD1 diagnostics and',len(results)-1,'negative controls; temporary outputs cleaned')

def main():
 global OUT,CASE
 parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--case',choices=['all','playback-identity'],default='all');CASE=parser.parse_args().case
 with tempfile.TemporaryDirectory(prefix='app-audio-check-') as scratch:
  OUT=Path(scratch)
  checks()
if __name__=='__main__':main()
