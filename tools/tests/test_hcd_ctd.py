#!/usr/bin/env python3
"""Compile the production CTD wrapper and check forwarding without board IO."""
from pathlib import Path
import os
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    source = (ROOT / 'components/usbh/usbh_ctd.c').read_text()
    old_nonzero = source.replace('        effective = 0;', '        effective = start;', 1)
    all_types_zero = source.replace('channel && channel->type == USB_DWC_XFER_TYPE_ISOCHRONOUS', 'channel', 1)
    assert old_nonzero != source and all_types_zero != source
    variants = [('s31-production', source, 1, False), ('other-production', source, 0, False),
                ('old-nonzero', old_nonzero, 1, True), ('all-types-zero', all_types_zero, 1, True)]
    compiler = shlex.split(os.environ.get('CC') or (
        '/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists()
        else shutil.which('clang') or 'cc'))
    sdk = []
    if sys.platform == 'darwin':
        sdk = ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()]
    with tempfile.TemporaryDirectory(prefix='usb-host-ctd-') as temporary:
        for name, body, target, negative in variants:
            directory = Path(temporary) / name
            (directory / 'hal').mkdir(parents=True)
            (directory / 'sdkconfig.h').write_text(f'#define CONFIG_IDF_TARGET_ESP32S31 {target}\n')
            (directory / 'hal/usb_dwc_hal.h').write_text('''#pragma once
#include <stdint.h>
enum {USB_DWC_XFER_TYPE_CTRL=0,USB_DWC_XFER_TYPE_ISOCHRONOUS=1,USB_DWC_XFER_TYPE_BULK=2,USB_DWC_XFER_TYPE_INTR=3};
typedef struct {struct {unsigned active;} flags;void *regs;int error;unsigned type;void *chan_ctx;} usb_dwc_hal_chan_t;
''')
            (directory / 'ctd_actual.c').write_text(body)
            binary = directory / 'ctd-test'
            command = [*compiler, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                       '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined', '-fno-omit-frame-pointer',
                       *sdk, '-I', str(directory), str(ROOT / 'tools/tests/hcd_ctd_test.c'), '-o', str(binary)]
            compiled = subprocess.run(command, capture_output=True, text=True, timeout=30)
            if compiled.returncode:
                raise RuntimeError(name + ': ' + compiled.stderr[-4000:])
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            log = run.stdout + run.stderr
            if negative:
                assert run.returncode != 0 and 'called.start ==' in log, (name, log[-4000:])
                print(name + ': PASS negative control rejected')
            else:
                assert run.returncode == 0, (name, log[-4000:])
                print(name + ': ' + log.strip())


if __name__ == '__main__':
    main()
