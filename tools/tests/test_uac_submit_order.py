#!/usr/bin/env python3
"""Extract actual UAC callers; deterministically overlap app and client submits."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
from test_uac_hs import function, module

SIGNATURES = ['static void _uac_trace_stream_transfer(', 'static void _uac_trace_tx_pcm(',
              'static usbh_txpcm_token_t _uac_capture_before_submit(',
              'static esp_err_t _uac_submit_stream_transfer(',
              'static void _uac_tx_return_free(',
              'static uint32_t _uac_fill_tx_xfer_packets(',
              'static void stream_tx_xfer_submit(', 'static void stream_tx_xfer_done(',
              'esp_err_t uac_host_device_write(']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, help='Keep outputs in a reusable directory; otherwise clean them automatically')
    parser.add_argument('--baseline-only', action='store_true')
    parser.add_argument('--source', type=Path, help='Read a preserved generated source for a baseline reproduction')
    args = parser.parse_args()
    if args.out is None:
        with tempfile.TemporaryDirectory(prefix='uac-submit-order-') as directory:
            run_checks(args, Path(directory))
    else:
        out = args.out.resolve()
        out.mkdir(parents=True, exist_ok=True)
        run_checks(args, out)


def run_checks(args, out):
    patcher = module('patch_uac_hs')
    if args.source:
        assert args.baseline_only, '--source is only for an immutable baseline'
        source = args.source.read_text()
    else:
        original = (ROOT / 'managed_components/espressif__usb_host_uac/uac_host.c').read_text()
        patcher.check_hcd((ROOT / 'managed_components/espressif__usb/src/hcd_dwc.c').read_text())
        source = patcher.patch(module('patch_uac_cleanup').patch(original))
    compiler = shlex.split(os.environ.get('CC') or (
        '/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists()
        else shutil.which('clang') or 'cc'))
    flags = [*compiler, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
               '-pthread', '-fno-omit-frame-pointer', '-fsanitize=address,undefined', '-I', str(out)]
    if sys.platform == 'darwin':
        flags += ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()]
    if args.baseline_only:
        variants = [('baseline', source, [('order', 'PCM consumption order differs from real submit entry order'),
            ('failure', 'failed submit lost reusable URB owner'), ('gap', 'cross-bin completion gap omitted')])]
    else:
        tx = function(source, 'static void stream_tx_xfer_submit(')
        early = tx.replace('        const esp_err_t ret = _uac_submit_stream_transfer(out_xfer);',
            '        xSemaphoreGive(iface->ringbuf_mutex);\n        const esp_err_t ret = _uac_submit_stream_transfer(out_xfer);')
        early = early.replace('        xSemaphoreGive(iface->ringbuf_mutex);\n        if (unlikely(actual_num_bytes',
                              '        if (unlikely(actual_num_bytes', 1)
        missing_owner = tx.replace('            _uac_tx_return_free(iface, out_xfer);', '            (void)0;', 1)
        missing_gap = source.replace('        stats->last_completion = snapshot.last_completion;', '')
        missing_gap = missing_gap.replace('        stats->completion_valid = snapshot.completion_valid;', '')
        assert early != tx and missing_owner != tx and missing_gap != source
        variants = [('positive', source, [('all', None)]),
            ('unlock-before-submit', source.replace(tx, early, 1), [('order', 'PCM consumption order differs from real submit entry order')]),
            ('lost-failed-owner', source.replace(tx, missing_owner, 1), [('failure', 'failed submit lost reusable URB owner')]),
            ('lost-cross-bin-gap', missing_gap, [('gap', 'cross-bin completion gap omitted')])]
    results = []
    for variant, actual, cases in variants:
        directory = out / variant; directory.mkdir(exist_ok=True)
        stats_start = actual.index('typedef struct {\n    TickType_t epoch, last_completion;')
        stats_end = actual.index('} uac_stream_stats_t;', stats_start) + len('} uac_stream_stats_t;')
        (directory / 'uac_stats.inc').write_text(actual[stats_start:stats_end] + '\n')
        signatures = [s for s in SIGNATURES if s in actual]
        (directory / 'uac_functions.inc').write_text('\n'.join(function(actual, name) for name in signatures))
        (directory / 'actual_generated_uac.c').write_text(actual)
        command = [*flags, '-I', str(directory), str(ROOT / 'tools/tests/uac_submit_order_test.c'), '-o', str(directory / 'test')]
        c = subprocess.run(command, capture_output=True, text=True)
        (directory / 'compile.log').write_text(c.stdout + c.stderr)
        (directory / 'compile-command.json').write_text(json.dumps(command, indent=2) + '\n')
        if c.returncode:
            raise RuntimeError(variant + ': ' + c.stderr[-4000:])
        for case, expected in cases:
            run = subprocess.run([str(directory / 'test'), *([] if case == 'all' else [case])], capture_output=True, text=True, timeout=10)
            text = run.stdout + run.stderr; log = directory / (case + '.log'); log.write_text(text)
            if expected:
                assert run.returncode != 0 and expected in text, (variant, case, run.returncode, text)
            else:
                assert run.returncode == 0 and 'PASS' in text, (variant, case, run.returncode, text)
            results.append({'variant': variant, 'case': case, 'expected_failure': expected, 'returncode': run.returncode, 'log': str(log)})
            print(variant + '/' + case + ': ' + text.strip())
    (out / 'result.json').write_text(json.dumps({'status': 'BASELINE_DEFECTS_REPRODUCED' if args.baseline_only else 'PASS',
        'hardware_io': False, 'actual_generated_source_sha256': hashlib.sha256(source.encode()).hexdigest(),
        'source_sha256': {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in [ROOT / 'components/usbh/tools/patch_uac_hs.py', Path(__file__), ROOT / 'tools/tests/uac_submit_order_test.c']},
        'cases': results, 'limit': 'Controlled application/client scheduling in native stubs; no claim that this interleaving caused a particular hardware failure.'}, indent=2) + '\n')


if __name__ == '__main__':
    main()
