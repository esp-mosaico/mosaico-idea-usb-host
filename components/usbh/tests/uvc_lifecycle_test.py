#!/usr/bin/env python3
"""Compile exact production lifecycle functions with deterministic interleavings."""
import os
from pathlib import Path
import re
import shutil
import subprocess

root = Path(__file__).resolve().parents[3]
out = root / 'build-test/uvc-lifecycle'
out.mkdir(parents=True, exist_ok=True)
usbh = (root/'components/usbh/usbh_uvc.c').read_text()
camera = (root/'components/app_cam/app_cam.c').read_text()

def function(source, name):
    match = re.search(r'^(?:static )?(?:[\w*]+\s+)+%s\([^;]*?\)\s*\{' % re.escape(name), source, re.M)
    if not match:
        raise RuntimeError('missing production function '+name)
    depth, at = 1, match.end()
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[match.start():at]+'\n'

state = usbh[usbh.index('#define STREAMS'):usbh.index('static void publish_locked')]
(out/'uvc_lifecycle_state.inc').write_text(state)
functions = '\n'.join(function(usbh,name) for name in [
    'stream_cb','frame_cb','close_locked','resume_locked','uvc_task','usbh_uvc_gone',
    'usbh_cam_start','usbh_cam_stop','usbh_cam_frame_return'])
mailbox = '\n'.join(function(camera,name) for name in ['on_frame','take','stop_stream'])
(out/'uvc_lifecycle_functions.inc').write_text(functions)
(out/'camera_mailbox_functions.inc').write_text(mailbox)
cc = os.environ.get('CC') or shutil.which('/opt/homebrew/opt/llvm/bin/clang') or shutil.which('cc')
flags = ['-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-function',
         '-Wno-unused-variable','-Wno-unused-parameter','-fsanitize=address,undefined']
if os.uname().sysname == 'Darwin':
    flags += ['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()]
flags += ['-I'+str(root/'components/usbh/tests/stubs'),'-I'+str(root/'components/usbh/include'),
          '-I'+str(root/'components/app_types/include'),'-I'+str(out)]
source = root/'components/usbh/tests/uvc_lifecycle_test.c'

def run(label):
    binary=out/label
    subprocess.run([cc,*flags,str(source),'-o',str(binary)],check=True)
    return subprocess.run([str(binary)],capture_output=True,text=True)

fixed=run('fixed')
print(fixed.stdout,end='')
if fixed.returncode:
    raise RuntimeError(fixed.stderr)

# Restore only the old check-before-lock race, then run identical journeys.
new='''    usbh_frame_t old = {0};
    portENTER_CRITICAL(&c.mux);
    if (!c.streaming) {
        portEXIT_CRITICAL(&c.mux);
        return false;
    }'''
old='''    if (!c.streaming) {
        return false;
    }
    usbh_frame_t old = {0};
    portENTER_CRITICAL(&c.mux);'''
if mailbox.count(new)!=1:
    raise RuntimeError('stop-gate negative control no longer matches')
(out/'camera_mailbox_functions.inc').write_text(mailbox.replace(new,old))
negative=run('old-gate')
(out/'camera_mailbox_functions.inc').write_text(mailbox)
(out/'old-gate.log').write_text(negative.stdout+negative.stderr)
if negative.returncode == 0 or 'stop_gate_prevents_late_mailbox_publish' not in negative.stderr:
    raise RuntimeError('old-gate negative control failed outside the expected interleaving: '+negative.stderr)
print('PASS negative control: old gate publishes a frame after the stop drain')

new='''    const esp_err_t err = uvc_host_stream_close(s.hdl);
    if (err != ESP_OK) {
        return err;
    }'''
old='''    const esp_err_t err = uvc_host_stream_close(s.hdl);
    (void)err;'''
if functions.count(new)!=1:
    raise RuntimeError('failed-close negative control no longer matches')
(out/'uvc_lifecycle_functions.inc').write_text(functions.replace(new,old))
negative=run('ignored-close')
(out/'uvc_lifecycle_functions.inc').write_text(functions)
(out/'ignored-close.log').write_text(negative.stdout+negative.stderr)
if negative.returncode == 0 or 'failed_driver_close_blocks_reopen' not in negative.stderr:
    raise RuntimeError('ignored-close negative control failed outside expected ownership check: '+negative.stderr)
print('PASS negative control: ignoring driver close loses the retained owner')

# The old wrapper ignores both PM events although the pinned driver paused it.
old_callback = '''static void stream_cb(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
        ev_t ev = {.type = EV_DISCONNECTED, .hdl = event->device_disconnected.stream_hdl,
                   .epoch = (uint32_t)(uintptr_t)user_ctx};
        xQueueSend(s.q, &ev, 0);
    } else if (event->type == UVC_HOST_TRANSFER_ERROR) {
        ESP_LOGW(TAG, "transfer error: %s", esp_err_to_name(event->transfer_error.error));
    }
}
'''
(out/'uvc_lifecycle_functions.inc').write_text(functions.replace(function(usbh,'stream_cb'),old_callback))
negative=run('ignored-bus-resume')
(out/'uvc_lifecycle_functions.inc').write_text(functions)
(out/'ignored-bus-resume.log').write_text(negative.stdout+negative.stderr)
if negative.returncode == 0 or 'bus_resume_preserves_stream_owner_and_format' not in negative.stderr:
    raise RuntimeError('bus-resume negative control failed outside expected PM check: '+negative.stderr)
print('PASS negative control: old wrapper ignores bus suspend/resume and never rearms the stream')
