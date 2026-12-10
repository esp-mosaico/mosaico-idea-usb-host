#!/usr/bin/env python3
"""Exercise the real pinned UAC open-failure cleanup under ASan and UBSan."""
import importlib.util
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
OUT = ROOT / 'build-test/uac-cleanup'
SOURCE = ROOT / 'managed_components/espressif__usb_host_uac/uac_host.c'


def fail_block(source):
    start = source.index('\nesp_err_t uac_host_device_open(')
    end = source.index('\nesp_err_t uac_host_device_open_with_vid_pid(', start)
    function = source[start:end].rstrip()
    label = function.rindex('\nfail:')
    block = function[label + 1:]
    if not block.endswith('\n}') or block.count('return ret;') != 1:
        raise RuntimeError('Pinned UAC open failure block changed; review the test extraction')
    return block + '\n'


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, **kwargs)


def function(source, name):
    found = re.search(r'^(?:static )?(?:[\w*]+\s+)+%s\([^;]*?\)\s*\{' % re.escape(name), source, re.M)
    if not found:
        raise RuntimeError('Missing production function ' + name)
    depth, at = 1, found.end()
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[found.start():at] + '\n'


def check_bus_lifecycle(compiler, flags):
    wrapper = (ROOT / 'components/usbh/usbh_uac.c').read_text()
    state = wrapper[wrapper.index('#define ALTS'):wrapper.index('/* Caller holds this side')]
    functions = '\n'.join(function(wrapper, name) for name in (
        'publish_locked', 'bus_paused_locked', 'usbh_uac_bus_event', 'recover_side', 'usbh_uac_gone',
        'alt_has', 'usable', 'start_any', 'widen', 'narrow', 'start_side', 'stop_side',
        'usbh_spk_write', 'usbh_mic_read'))
    # An ignored bus event reproduces the old wrapper's cancelled-URB stall.
    old_event = 'void usbh_uac_bus_event(uint8_t addr, bool suspended) { (void)addr; (void)suspended; }\n'
    negative = functions.replace(function(wrapper, 'usbh_uac_bus_event'), old_event)
    no_rearm = functions.replace(function(wrapper, 'recover_side'),
                                'static void recover_side(side_t *sd) { (void)sd; }\n')
    for label, bodies in [('bus-fixed', functions), ('bus-ignored-event', negative), ('bus-no-rearm', no_rearm)]:
        directory = OUT / label
        directory.mkdir(exist_ok=True)
        (directory / 'uac_pm_state.inc').write_text(state)
        (directory / 'uac_pm_functions.inc').write_text(bodies)
        binary = directory / 'bus-test'
        compiled = run([*compiler, *flags, '-Wno-unused-function', '-Wno-unused-variable',
                        '-Wno-unused-parameter', '-DUAC_PM_TEST', '-I', str(directory),
                        '-I', str(ROOT / 'components/usbh/tests/stubs'),
                        '-I', str(ROOT / 'components/usbh/include'),
                        str(ROOT / 'tools/uac_cleanup_test.c'), '-o', str(binary)])
        (directory / 'compile.log').write_text(compiled.stdout + compiled.stderr)
        if compiled.returncode:
            raise RuntimeError(label + ' compile failed: ' + compiled.stderr[-3000:])
        result = run([str(binary)])
        (directory / 'run.log').write_text(result.stdout + result.stderr)
        if label == 'bus-fixed':
            if result.returncode:
                raise RuntimeError('Bus lifecycle failed: ' + result.stderr[-2000:])
            print(result.stdout.strip())
        elif result.returncode == 0 or 'bus_resume_rearms_only_owned_streams' not in result.stderr:
            raise RuntimeError('Ignored-event negative control missed its intended PM assertion: ' + result.stderr[-2000:])
        elif label == 'bus-ignored-event':
            print('PASS UAC negative control: ignored root bus event leaves cancelled isochronous URBs unrearmed')
        else:
            if 'mic_driver.queued && spk_driver.queued' not in result.stderr:
                raise RuntimeError('Missing-rearm negative control failed before queue recovery: ' + result.stderr[-2000:])
            print('PASS UAC negative control: cancelled isochronous queues stay empty without owner-task rearm')


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('uac_patch', ROOT / 'components/usbh/tools/patch_uac_cleanup.py')
    patcher = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(patcher)
    original = SOURCE.read_text()
    patched = patcher.patch(original)
    compiler = shlex.split(os.environ.get('CC') or (
        '/opt/homebrew/opt/llvm/bin/clang' if pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').exists()
        else shutil.which('clang') or 'cc'))
    flags = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
             '-fno-omit-frame-pointer', '-fsanitize=address,undefined']
    if sys.platform == 'darwin':
        sdk = run(['xcrun', '--show-sdk-path'], check=True).stdout.strip()
        flags += ['-isysroot', sdk]
    binaries = {}
    for name, text in [('patched', patched), ('original', original)]:
        directory = OUT / name
        directory.mkdir(exist_ok=True)
        (directory / 'uac_cleanup.inc').write_text(fail_block(text))
        binary = directory / 'cleanup-test'
        compiled = run([*compiler, *flags, '-I', str(directory),
                        str(ROOT / 'tools/uac_cleanup_test.c'), '-o', str(binary)])
        (directory / 'compile.log').write_text(compiled.stdout + compiled.stderr)
        if compiled.returncode:
            raise RuntimeError(f'{name} compile failed: {compiled.stderr[-2000:]}')
        binaries[name] = binary
    env = dict(os.environ, UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    fixed = run([str(binaries['patched'])], env=env)
    (OUT / 'patched/run.log').write_text(fixed.stdout + fixed.stderr)
    if fixed.returncode:
        raise RuntimeError(f'Patched cleanup failed: {fixed.stderr[-2000:]}')
    print(fixed.stdout.strip())
    for label, scenario, evidence in [('null-interface', '0', 'null pointer'),
                                      ('freed-interface', '1', 'heap-use-after-free')]:
        negative = run([str(binaries['original']), scenario], env=env)
        output = negative.stdout + negative.stderr
        (OUT / f'original/{label}.log').write_text(output)
        if not negative.returncode or evidence not in output:
            raise RuntimeError(f'Original {label} negative control was not detected: {output[-1200:]}')
        print(f'PASS original {label} negative control ({evidence})')
    check_bus_lifecycle(compiler, flags)
    print(f'Logs: {OUT}')


if __name__ == '__main__':
    main()
