#!/usr/bin/env python3
"""Offline actual descriptor/lifecycle/UI regression for composite UAC2 limits."""
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
OUT = ROOT / 'build-test/composite-reason'
CORE = ROOT / 'components/usbh/usbh_core.c'
HOME = ROOT / 'components/app_ui/src/app_home.c'
UI = ROOT / 'components/app_ui'


def function(source, name):
    found = re.search(r'^(?:static )?(?:[\w*]+\s+)+\*?' + re.escape(name) + r'\([^;]*?\)\s*\{', source, re.M)
    if not found:
        raise ValueError('Missing production function ' + name)
    depth, at = 1, found.end()
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[found.start():at] + '\n'


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError('Negative-control source anchor changed: ' + old)
    return source.replace(old, new, 1)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    core, home = CORE.read_text(), HOME.read_text()
    app = (UI / 'src/app_ui.c').read_text()
    cc = shlex.split(os.environ.get('CC') or (
        '/opt/homebrew/opt/llvm/bin/clang' if Path('/opt/homebrew/opt/llvm/bin/clang').exists()
        else shutil.which('clang') or 'cc'))
    flags = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
             '-fno-omit-frame-pointer', '-fsanitize=address,undefined']
    if sys.platform == 'darwin':
        flags += ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()]
    includes = [UI / 'src', UI / 'include', UI / 'generated', ROOT / 'components/app_types/include']
    old_status = replace_once(core,
        '''        if (!(sl->config_reason == PDR_UAC2 && reason == PDR_UAC2 && status == PDS_UNSUPPORTED &&
              sl->d.status == PDS_READY)) {
            sl->d.status = status;
        }''', '        sl->d.status = status;')
    old_reason = replace_once(core,
        'sl->d.reason = reason != PDR_NONE ? reason : sl->config_reason;', 'sl->d.reason = reason;')
    old_home = replace_once(home,
        '''            const char *sub = why != PS__COUNT ? S(a, why)
                              : shown[i]->status == PDS_READY ? S(a, ui_speed_name(shown[i]->speed))
                                                             : S(a, ui_status_name(shown[i]->status));''',
        '''            (void)why;
            const char *sub = shown[i]->status == PDS_READY ? S(a, ui_speed_name(shown[i]->speed))
                                                            : S(a, ui_status_name(shown[i]->status));''')
    old_device = replace_once(home,
        '''    if (why != PS__COUNT) {
        snprintf(line, sizeof(line), "%s", S(a, why));''',
        '''    if (d->status != PDS_READY && why != PS__COUNT) {
        snprintf(line, sizeof(line), "%s", S(a, why));''')
    old_insert = replace_once(home,
        '''        if (why != PS__COUNT) {
            snprintf(line, sizeof(line), "%s", S(a, why));''',
        '''        if (d->status != PDS_READY && why != PS__COUNT) {
            snprintf(line, sizeof(line), "%s", S(a, why));''')
    variants = [('fixed', core, home, None),
                ('old-reason-clearing', old_reason, home, 'composite READY retains UAC2 reason'),
                ('old-order-dependent-status', old_status, home, 'callback order retains usable function'),
                ('old-home-hides-reason', core, old_home, 'UI Home limitation'),
                ('old-device-card-hides-reason', core, old_device, 'UI device card limitation'),
                ('old-insert-card-hides-reason', core, old_insert, 'UI insert card limitation')]
    report = []
    for name, core_source, home_source, failure in variants:
        directory = OUT / name
        directory.mkdir(exist_ok=True)
        state = core_source[core_source.index('typedef struct {'):core_source.index('static struct {')]
        classes = '\n'.join(re.findall(r'^#define UC_[^\n]+', (ROOT / 'components/usbh/usbh_priv.h').read_text(), re.M))
        (directory / 'composite_state.inc').write_text(classes + '\n' + state)
        (directory / 'composite_core_functions.inc').write_text('\n'.join(function(core_source, name_) for name_ in (
            'slot_of', 'kind_of', 'usbh_dev_update', 'usbh_utf16', 'str_desc', 'add_class', 'scan_config',
            'check_power', 'on_new', 'on_gone', 'reap_closing')))
        constants = '\n'.join(re.findall(r'^#define (?:HOME_LIST_Y|ROW_H|ROW_GAP|SHEET_BOTTOM|SHEET_BTN_Y)[^\n]*', home_source, re.M))
        ui_functions = '\n'.join(function(home_source, name_) for name_ in (
            'ui_glyph_for_kind', 'ui_kind_name', 'ui_speed_name', 'ui_status_name', 'ui_reason_name',
            'ui_dev_name', 'port_card', 'device_card', 'scrim', 'draw_card'))
        (directory / 'composite_ui_functions.inc').write_text(constants + '\n' +
            function(app, 'ui_dev') + function(app, 'ui_first') + ui_functions)
        binary = directory / 'composite-reason-test'
        command = [*cc, *flags, *('-I' + str(path) for path in [directory, *includes]),
                   str(ROOT / 'components/usbh/tests/composite_reason_test.c'),
                   str(UI / 'generated/app_strings.c'), '-o', str(binary)]
        compiled = subprocess.run(command, capture_output=True, text=True)
        (directory / 'compile.log').write_text(compiled.stdout + compiled.stderr)
        if compiled.returncode:
            raise RuntimeError(name + ' compile failed: ' + compiled.stderr[-5000:])
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        output = result.stdout + result.stderr
        (directory / 'run.log').write_text(output)
        if failure:
            if result.returncode == 0 or 'FAIL ' + failure not in output:
                raise AssertionError(name + ' did not fail at its intended assertion: ' + output[-2000:])
            print('PASS negative control: ' + name)
        elif result.returncode:
            raise AssertionError(name + ' failed: ' + output[-2000:])
        else:
            print(output.strip())
        report.append({'name': name, 'negative_control': bool(failure), 'status': 'PASS',
                       'returncode': result.returncode, 'log': str(directory / 'run.log')})
    (OUT / 'result.json').write_text(json.dumps({'status': 'PASS', 'hardware_io': False,
        'core_sha256': hashlib.sha256(core.encode()).hexdigest(),
        'home_sha256': hashlib.sha256(home.encode()).hexdigest(), 'variants': report}, indent=2) + '\n')
    print('Evidence: ' + str(OUT / 'result.json'))


if __name__ == '__main__':
    main()
