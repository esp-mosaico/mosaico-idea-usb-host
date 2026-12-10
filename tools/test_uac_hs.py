#!/usr/bin/env python3
"""Compile actual UAC start/TX functions for FS/HS rates and regression controls."""
import importlib.util
import os
import pathlib
import shlex
import shutil
import subprocess
import sys

ROOT=pathlib.Path(__file__).resolve().parents[1]
OUT=ROOT/'build-test/uac-hs'

def module(name):
    spec=importlib.util.spec_from_file_location(name,ROOT/'components/usbh/tools'/f'{name}.py')
    loaded=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded

def function(source, signature):
    start=source.index(signature)
    opening=source.index('{',start)
    depth=1
    for end in range(opening+1,len(source)):
        if source[end]=='{': depth+=1
        elif source[end]=='}': depth-=1
        if depth==0:
            return source[start:end+1]+'\n'
    raise ValueError('unterminated UAC function')

def main():
    OUT.mkdir(parents=True,exist_ok=True)
    source=(ROOT/'managed_components/espressif__usb_host_uac/uac_host.c').read_text()
    cleanup=module('patch_uac_cleanup').patch(source)
    patcher=module('patch_uac_hs')
    hcd=(ROOT/'managed_components/espressif__usb/src/hcd_dwc.c').read_text()
    patcher.check_hcd(hcd)
    try:
        patcher.check_hcd(hcd+'\n')
    except ValueError:
        pass
    else:
        raise AssertionError('changed HCD source must fail closed')
    patched=patcher.patch(cleanup)
    try:
        patcher.patch(cleanup+'\n')
    except ValueError:
        pass
    else:
        raise AssertionError('changed UAC source must fail closed')
    compiler=shlex.split(os.environ.get('CC') or (
        '/opt/homebrew/opt/llvm/bin/clang' if pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').exists()
        else shutil.which('clang') or 'cc'))
    flags=['-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-fno-omit-frame-pointer','-fsanitize=address,undefined']
    if sys.platform=='darwin':
        sdk=subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()
        flags+=['-isysroot',sdk]
    variants=[('patched',patched,None),('old-ms-packets',cleanup,'HS 48k stereo16 125us'),
              ('old-short-queue',patched.replace('iface->packet_num = (uint8_t)packets;',
               '(void)packets; iface->packet_num = CONFIG_UAC_NUM_PACKETS_PER_URB;'),'HS 48k stereo16 125us'),
              ('old-fraction-base',patched.replace('iface->packet_frac_accum >= iface->packet_time_base','iface->packet_frac_accum >= 1000')
               .replace('iface->packet_frac_accum -= iface->packet_time_base','iface->packet_frac_accum -= 1000'),'HS 44.1k stereo16 125us'),
              ('ignored-interval',patched.replace('service_ticks = 1U << (interval - 1);','service_ticks = 1;'),'HS 44.1k stereo16 250us')]
    for name,text,expected_failure in variants:
        directory=OUT/name;directory.mkdir(exist_ok=True)
        parts=[]
        if '_uac_prepare_packet_timing(' in text:
            parts.append(function(text,'static esp_err_t _uac_prepare_packet_timing('))
        parts.append(function(text,'static uint32_t _uac_fill_tx_xfer_packets('))
        parts.append(function(text,'esp_err_t uac_host_device_start('))
        (directory/'uac_hs_functions.inc').write_text('\n'.join(parts))
        binary=directory/'uac-hs-test'
        compile_result=subprocess.run([*compiler,*flags,'-I',str(directory),str(ROOT/'tools/uac_hs_test.c'),'-o',str(binary)],
                                      capture_output=True,text=True)
        (directory/'compile.log').write_text(compile_result.stdout+compile_result.stderr)
        if compile_result.returncode:
            raise RuntimeError(f'{name} compile failed: {compile_result.stderr[-2000:]}')
        run=subprocess.run([str(binary)],capture_output=True,text=True)
        output=run.stdout+run.stderr
        (directory/'run.log').write_text(output)
        if expected_failure:
            if not run.returncode or f'FAIL {expected_failure}' not in output:
                raise RuntimeError(f'{name} negative control did not fail at the expected case: {output[-2000:]}')
            print(f'PASS {name} negative control ({expected_failure})')
        elif run.returncode:
            raise RuntimeError(f'{name} failed: {output[-2000:]}')
        else:
            print(output.strip())
    print(f'Logs: {OUT}')

if __name__=='__main__':
    main()
