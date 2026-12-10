#!/usr/bin/env python3
"""Run actual patched 1.5.0 RX/TX callbacks and ISOC diagnostics under sanitizers."""
import os
import pathlib
import shlex
import shutil
import subprocess
import sys

from test_uac_hs import function, module

ROOT = pathlib.Path(__file__).resolve().parents[1]
OUT = ROOT / 'build-test/uac-stream'


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    original = (ROOT / 'managed_components/espressif__usb_host_uac/uac_host.c').read_text()
    patcher = module('patch_uac_hs')
    patcher.check_hcd((ROOT / 'managed_components/espressif__usb/src/hcd_dwc.c').read_text())
    patched = patcher.patch(module('patch_uac_cleanup').patch(original))
    compiler = shlex.split(os.environ.get('CC') or (
        '/opt/homebrew/opt/llvm/bin/clang' if pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').exists()
        else shutil.which('clang') or 'cc'))
    flags = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
             '-fno-omit-frame-pointer', '-fsanitize=address,undefined']
    if sys.platform == 'darwin':
        flags += ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()]
    signatures = ['static void _uac_trace_stream_transfer(', 'static void _uac_trace_tx_pcm(',
                  'static usbh_txpcm_token_t _uac_capture_before_submit(',
                  'static void _uac_capture_end(uac_iface_t *iface)\n{',
                  'static esp_err_t _uac_submit_stream_transfer(',
                  'static void _uac_tx_return_free(',
                  'static void stream_rx_xfer_done(', 'static uint32_t _uac_fill_tx_xfer_packets(',
                  'static void stream_tx_xfer_submit(', 'static void stream_tx_xfer_done(',
                  'static esp_err_t uac_host_interface_resume(']
    variants = [('patched', patched, None),
                ('old-packet-only-trace', patched.replace(
                    '    _uac_trace_tx_pcm(transfer);', '    if (false) _uac_trace_tx_pcm(transfer);'),
                 'FAIL TX actual PCM discontinuity'),
                ('lost-history-at-bin', patched.replace('stats->pcm_prev = snapshot.pcm_prev;', '')
                    .replace('stats->pcm_prev2 = snapshot.pcm_prev2;', ''),
                 'FAIL PCM continuity crosses five-second bin'),
                ('rx-ignores-actual-size', patched.replace(
                    '_ring_buffer_push(iface->ringbuf, in_xfer->data_buffer + i * requested_num_bytes, actual_num_bytes, 0);',
                    '_ring_buffer_push(iface->ringbuf, in_xfer->data_buffer + i * requested_num_bytes, requested_num_bytes, 0);'),
                 'FAIL RX requested196 actual192/188/196 layout'),
                ('rx-uses-actual-stride', patched.replace(
                    'in_xfer->data_buffer + i * requested_num_bytes, actual_num_bytes, 0',
                    'in_xfer->data_buffer + i * actual_num_bytes, actual_num_bytes, 0'),
                 'FAIL RX requested196 actual192/188/196 layout'),
                ('ignored-packet-status', patched.replace(
                    'if (packet->status == USB_TRANSFER_STATUS_SKIPPED)',
                    'if (false)'), 'FAIL RX packet statuses')]
    for name, source, expected_failure in variants:
        directory = OUT / name
        directory.mkdir(exist_ok=True)
        (directory / 'uac_stream_stats.inc').write_text(patcher.STATS_TYPE)
        (directory / 'uac_stream_functions.inc').write_text('\n'.join(function(source, sig) for sig in signatures))
        binary = directory / 'stream-test'
        compiled = subprocess.run([*compiler, *flags, '-I', str(directory),
                                   str(ROOT / 'tools/uac_stream_test.c'), '-o', str(binary)],
                                  capture_output=True, text=True)
        (directory / 'compile.log').write_text(compiled.stdout + compiled.stderr)
        if compiled.returncode:
            raise RuntimeError(f'{name} compile failed: {compiled.stderr[-2400:]}')
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        output = result.stdout + result.stderr
        (directory / 'run.log').write_text(output)
        if expected_failure:
            if result.returncode == 0 or expected_failure not in output:
                raise RuntimeError(f'{name} negative control did not detect its fault: {output[-2000:]}')
            print(f'PASS {name} negative control')
        elif result.returncode:
            raise RuntimeError(f'{name} failed: {output[-2000:]}')
        else:
            print(output.strip())
            negative = subprocess.run([str(binary), 'broken-waveform'], capture_output=True, text=True)
            negative_output = negative.stdout + negative.stderr
            (directory / 'broken-waveform.log').write_text(negative_output)
            if negative.returncode == 0 or 'FAIL TX waveform discontinuity negative control' not in negative_output:
                raise RuntimeError(f'Corrupted waveform was not rejected: {negative_output[-2000:]}')
            print('PASS actual URB-boundary waveform discontinuity negative control')
    print(f'Logs: {OUT}')


if __name__ == '__main__':
    main()
