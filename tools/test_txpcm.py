#!/usr/bin/env python3
"""Actual HOST OUT submit/completion+private module, native semantic controls."""
import importlib.util,json,hashlib,os,shlex,shutil,subprocess,sys
from pathlib import Path
from test_uac_hs import module,function
ROOT=Path(__file__).resolve().parents[1];OUT=ROOT/'build-test/txpcm'
CC=shlex.split(os.environ.get('CC') or ('/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists() else shutil.which('clang') or 'cc'))

def run(name,capture,driver,expected=None):
 d=OUT/name;d.mkdir(parents=True,exist_ok=True)
 for folder in ['freertos','usb']:(d/folder).mkdir(exist_ok=True)
 (d/'esp_attr.h').write_text('#define EXT_RAM_BSS_ATTR\n')
 (d/'esp_timer.h').write_text('#include <stdint.h>\nint64_t esp_timer_get_time(void);\n')
 (d/'freertos/FreeRTOS.h').write_text('#pragma once\n#include <pthread.h>\ntypedef pthread_mutex_t portMUX_TYPE;\n#define portMUX_INITIALIZER_UNLOCKED PTHREAD_MUTEX_INITIALIZER\n#define portENTER_CRITICAL(p) pthread_mutex_lock(p)\n#define portEXIT_CRITICAL(p) pthread_mutex_unlock(p)\n')
 (d/'freertos/task.h').write_text('')
 (d/'usb/usb_host.h').write_text('''#pragma once
#include <stdint.h>
enum { USB_TRANSFER_STATUS_COMPLETED, USB_TRANSFER_STATUS_SKIPPED, USB_TRANSFER_STATUS_ERROR, USB_TRANSFER_STATUS_NO_DEVICE, USB_TRANSFER_STATUS_CANCELED };
typedef struct {int num_bytes,actual_num_bytes,status;} usb_isoc_packet_desc_t;
typedef struct usb_transfer_s usb_transfer_t;
struct usb_transfer_s {uint8_t *data_buffer;int data_buffer_size,num_bytes,actual_num_bytes,status,num_isoc_packets;uint8_t bEndpointAddress;void *context;usb_isoc_packet_desc_t isoc_packet_desc[64];};
''')
 capture=capture.replace('    const uint8_t *source = transfer->data_buffer;','    native_pause(1);\n    const uint8_t *source = transfer->data_buffer;',1)
 capture=capture.replace('    memcpy(response+TXPCM_HEADER,','    native_pause(2);\n    memcpy(response+TXPCM_HEADER,',1)
 (d/'txpcm_module.inc').write_text(capture)
 patcher=module('patch_uac_hs');(d/'txpcm_stats.inc').write_text(patcher.STATS_TYPE)
 signatures=['static void _uac_trace_stream_transfer(','static void _uac_trace_tx_pcm(','static usbh_txpcm_token_t _uac_capture_before_submit(','static void _uac_capture_end(','static esp_err_t _uac_submit_stream_transfer(','static void stream_tx_xfer_done(','static esp_err_t uac_host_interface_suspend(']
 def definition(signature):
  at=0
  while True:
   start=driver.index(signature,at);opening=driver.index('{',start);semi=driver.find(';',start,opening)
   if semi<0:return function(driver[start:],signature)
   at=semi+1
 (d/'txpcm_functions.inc').write_text('\n'.join(definition(s) for s in signatures))
 sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if sys.platform=='darwin' else [];binary=d/'txpcm-test'
 cmd=[*CC,'-std=gnu11','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-parameter','-pthread','-fno-omit-frame-pointer','-fsanitize=address,undefined',*sdk,'-I',str(d),'-I',str(ROOT/'components/usbh/include'),str(ROOT/'tools/txpcm_test.c'),'-o',str(binary)]
 c=subprocess.run(cmd,capture_output=True,text=True);(d/'compile.log').write_text(c.stdout+c.stderr)
 if c.returncode:raise RuntimeError(c.stderr)
 r=subprocess.run([str(binary)],capture_output=True,text=True,timeout=20);log=r.stdout+r.stderr;(d/'run.log').write_text(log)
 if expected:
  if not r.returncode or expected not in log:raise AssertionError(name+' negative control failed to detect defect\n'+log)
 elif r.returncode:raise AssertionError(name+'\n'+log)
 print(name+': '+log.strip());return {'variant':name,'status':'PASS','negative_control':bool(expected),'module_sha256':hashlib.sha256(capture.encode()).hexdigest(),'log':str(d/'run.log')}

def main():
 capture=(ROOT/'components/usbh/usbh_pcm_diag.c').read_text();original=(ROOT/'managed_components/espressif__usb_host_uac/uac_host.c').read_text();driver=module('patch_uac_hs').patch(module('patch_uac_cleanup').patch(original));results=[run('fixed',capture,driver)]
 results.append(run('early-ready',capture.replace('!s_pcm.writer && !s_pcm.pending_results','!s_pcm.writer',1),driver,'early callback published before submit result'))
 results.append(run('ignore-packet-status',capture.replace('if (packet->status != USB_TRANSFER_STATUS_COMPLETED)','if (false && packet->status != USB_TRANSFER_STATUS_COMPLETED)',1),driver,'invalid condition not published (packet)'))
 results.append(run('ignore-order',capture.replace('if (token->ticket != s_pcm.expected_ticket)','if (false && token->ticket != s_pcm.expected_ticket)',1),driver,'invalid condition not published (order)'))
 call='    usbh_txpcm_complete(iface, iface->pcm_epoch, out_xfer);';assert driver.count(call)==1
 late=driver.replace(call,'',1).replace('        stream_tx_xfer_submit(out_xfer);','        stream_tx_xfer_submit(out_xfer);\n'+call,1)
 results.append(run('copy-after-refill',capture,late,'completed PCM differs from LEFT before refill'))
 results.append(run('stale-sequence',capture.replace('if (seq != s_pcm.meta.seq)','if (false && seq != s_pcm.meta.seq)',1),driver,'old sequence served new snapshot'))
 results.append(run('publish-during-copy',capture.replace('!s_pcm.writer && !s_pcm.pending_results','!s_pcm.pending_results',1),driver,'abort published data while worker still copying'))
 (OUT/'checks.json').write_text(json.dumps(results,indent=2)+'\n')
if __name__=='__main__':main()
