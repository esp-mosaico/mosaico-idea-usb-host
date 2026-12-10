#!/usr/bin/env python3
"""Actual pinned screenshot/request methods with synthetic frames; no transports."""
from __future__ import annotations

import asyncio
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('gateway_serial_screen_safe', ROOT/'tools/gateway_serial_screen_safe.py')
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)
guard.verify_sources(guard.DEFAULT_SDK_TOOLS)
if str(guard.DEFAULT_SDK_TOOLS) not in sys.path:
    sys.path.insert(0,str(guard.DEFAULT_SDK_TOOLS))
from iris_gateway import session as session_module
from iris_gateway.link import SerialLink
from iris_gateway.protocol import Channel, MediaType, Frame, ProtocolError

DeviceSession = session_module.DeviceSession
ORIGINAL_REQUEST = DeviceSession._request_unlocked
ORIGINAL_SCREENSHOT = DeviceSession.screenshot
INSTALL = guard.install_guard(guard.DEFAULT_SDK_TOOLS)
DATA = b'\xff\xd8'+bytes((i*73+19)&255 for i in range(12017))+b'\xff\xd9'
EVIDENCE = {}


class SyntheticScreen:
    def __init__(self, *, console=True, partial=None, failure=None, reject_large=False):
        self.session=object.__new__(DeviceSession)
        self.session._console=console
        self.session._closed=False
        self.session._binding_generation=0
        self.session._ready=asyncio.Event();self.session._ready.set()
        self.session._request_lock=asyncio.Lock()
        self.session._request_id=0
        self.session._pending={}
        self.session.info=SimpleNamespace(max_payload=4000)
        self.session._send=self.send
        self.partial=partial;self.failure=failure;self.reject_large=reject_large
        self.calls=[];self.stream_id=0x12345678

    async def send(self,channel,type_,payload=b'',*,request_id=0,stream_id=0,**kwargs):
        self.calls.append((channel,type_,payload,request_id,stream_id))
        if channel!=Channel.SCREEN:
            raise AssertionError('synthetic screenshot used another channel')
        if type_==MediaType.OPEN:
            desc=struct.pack('<HHHHIHH',0,0,480,480,0,3,45)
            total=0 if self.failure=='zero-total' else 16*1024*1024+1 if self.failure=='huge-total' else len(DATA)
            frame=Frame(channel,MediaType.OPENED,stream_id=0 if self.failure=='zero-stream' else self.stream_id,payload=desc+struct.pack('<I',total))
            if self.failure=='open-type':frame.type=MediaType.DATA
            if self.failure=='open-short':frame.payload=frame.payload[:-1]
        elif type_==MediaType.READ:
            if self.failure=='timeout':raise TimeoutError('synthetic read timeout')
            if self.failure=='cancel':raise asyncio.CancelledError('synthetic cancellation')
            offset,maximum,reserved=struct.unpack('<IHH',payload)
            if reserved:raise AssertionError('reserved field changed')
            if self.reject_large and maximum>480:
                raise TimeoutError('synthetic peer requires bounded read')
            take=min(maximum,self.partial or maximum,len(DATA)-offset)
            chunk=DATA[offset:offset+take]
            finished=offset+take==len(DATA)
            if self.failure=='oversize-original-maximum':chunk=DATA[offset:offset+3937];finished=False
            if self.failure=='empty':chunk=b'';finished=False
            if self.failure=='premature-eof':finished=True
            if self.failure=='missing-eof':finished=False
            returned_offset=offset+1 if self.failure=='offset' else offset
            total=len(DATA)+1 if self.failure=='total' else len(DATA)
            body=struct.pack('<II',returned_offset,total)+chunk
            if finished:
                crc=zlib.crc32(DATA)^(1 if self.failure=='crc' else 0)
                body+=struct.pack('<I',crc)
            frame=Frame(channel,MediaType.DATA,flags=(1<<4) if finished else 0,
                        stream_id=stream_id+1 if self.failure=='stream' else stream_id,payload=body)
            if self.failure=='data-type':frame.type=MediaType.OPENED
            if self.failure=='data-short':frame.payload=b'bad'
        elif type_==MediaType.CLOSE:
            if self.failure=='close-error':raise TimeoutError('synthetic close error')
            frame=Frame(channel,MediaType.CLOSE,stream_id=stream_id)
        else:raise AssertionError('unexpected screenshot operation')
        self.session._pending[request_id].set_result(frame)

    def reads(self):return [call for call in self.calls if call[1]==MediaType.READ]
    def closes(self):return [call for call in self.calls if call[1]==MediaType.CLOSE]


class ScreenshotTests(unittest.IsolatedAsyncioTestCase):
    async def test_actual_screenshot_complete_crc_hash_and_close(self):
        fake=SyntheticScreen(console=True,reject_large=True)
        metadata,data=await fake.session.screenshot({'quality':45})
        self.assertEqual(data,DATA)
        self.assertEqual(hashlib.sha256(data).digest(),hashlib.sha256(DATA).digest())
        self.assertEqual(metadata['quality'],45)
        self.assertEqual(len(fake.closes()),1)
        self.assertEqual(fake.closes()[0][4],fake.stream_id)
        maxima=[struct.unpack('<IHH',call[2])[1] for call in fake.reads()]
        self.assertEqual(max(maxima),480)
        self.assertTrue(all(0<value<=480 for value in maxima))
        self.assertEqual(len(set(call[3] for call in fake.calls)),len(fake.calls),'request called twice')
        self.assertFalse(fake.session._pending)
        self.assertIs(DeviceSession.screenshot,ORIGINAL_SCREENSHOT)
        EVIDENCE['actual-console']={'bytes':len(data),'sha256':hashlib.sha256(data).hexdigest(),
            'crc32':zlib.crc32(data),'read_count':len(maxima),'max_requested':max(maxima),'close_count':len(fake.closes())}

    async def test_partial_chunks_preserve_all_offsets_and_bytes(self):
        fake=SyntheticScreen(partial=113,reject_large=True)
        _,data=await fake.session.screenshot()
        self.assertEqual(data,DATA)
        offsets=[struct.unpack('<IHH',call[2])[0] for call in fake.reads()]
        self.assertEqual(offsets,list(range(0,len(DATA),113)))
        self.assertEqual(len(fake.closes()),1)
        EVIDENCE['partial']={'bytes':len(data),'read_count':len(offsets),'close_count':1}

    async def test_nonconsole_data_request_size_unchanged(self):
        fake=SyntheticScreen(console=False)
        _,data=await fake.session.screenshot()
        self.assertEqual(data,DATA)
        self.assertEqual(struct.unpack('<IHH',fake.reads()[0][2])[1],3936)
        self.assertEqual(len(fake.closes()),1)
        EVIDENCE['actual-nonconsole']={'bytes':len(data),'first_requested':3936,'close_count':1}

    async def test_uncapped_original_is_effective_boundary_negative(self):
        fake=SyntheticScreen(reject_large=True)
        with patch.object(DeviceSession,'_request_unlocked',ORIGINAL_REQUEST):
            with self.assertRaisesRegex(TimeoutError,'synthetic peer requires bounded read'):
                await fake.session.screenshot()
        self.assertEqual(len(fake.reads()),1)
        self.assertEqual(struct.unpack('<IHH',fake.reads()[0][2])[1],3936)
        self.assertEqual(len(fake.closes()),1)
        EVIDENCE['uncapped-negative']={'synthetic_timeout':True,'read_count':1,'requested':3936,'close_count':1}

    async def test_original_open_validation_and_close_remain(self):
        for failure in ('open-type','open-short','zero-stream','zero-total','huge-total'):
            with self.subTest(failure=failure):
                fake=SyntheticScreen(failure=failure)
                with self.assertRaises(ProtocolError):await fake.session.screenshot()
                self.assertEqual(len(fake.reads()),0)
                self.assertEqual(len(fake.closes()),1)

    async def test_original_chunk_crc_terminal_and_identity_validation_remain(self):
        modes=('data-type','data-short','offset','stream','total','empty','premature-eof',
               'missing-eof','crc','oversize-original-maximum')
        for failure in modes:
            with self.subTest(failure=failure):
                fake=SyntheticScreen(failure=failure)
                with self.assertRaises(ProtocolError):await fake.session.screenshot()
                self.assertEqual(len(fake.closes()),1)
                self.assertFalse(fake.session._pending)
        EVIDENCE['retained-response-validation']=list(modes)

    async def test_timeout_and_cancellation_no_retry_close_once(self):
        for failure,exception in (('timeout',TimeoutError),('cancel',asyncio.CancelledError)):
            with self.subTest(failure=failure):
                fake=SyntheticScreen(failure=failure)
                with self.assertRaises(exception):await fake.session.screenshot()
                self.assertEqual(len(fake.reads()),1)
                self.assertEqual(len(fake.closes()),1)
                self.assertFalse(fake.session._pending)

    async def test_original_suppressed_close_error_contract(self):
        fake=SyntheticScreen(failure='close-error')
        _,data=await fake.session.screenshot()
        self.assertEqual(data,DATA)
        self.assertEqual(len(fake.closes()),1)


class ForwardingTests(unittest.IsolatedAsyncioTestCase):
    async def test_only_maximum_changes_once_with_same_timeout_stream_and_result(self):
        calls=[];result=object();timeout=object()
        async def original(*args,**kwargs):calls.append((args,kwargs));return result
        wrapped=guard._wrap_request(original);owner=SimpleNamespace(_console=True)
        payload=struct.pack('<IHH',0xfedcba98,65535,0)
        returned=await wrapped(owner,Channel.SCREEN,MediaType.READ,payload,timeout,stream_id=0x1234)
        self.assertIs(returned,result);self.assertEqual(len(calls),1)
        args,kwargs=calls[0]
        self.assertIs(args[0],owner);self.assertEqual(args[1:3],(Channel.SCREEN,MediaType.READ))
        self.assertEqual(args[3],payload[:4]+struct.pack('<H',480)+payload[6:])
        self.assertIs(args[4],timeout);self.assertEqual(kwargs,{'stream_id':0x1234})

    async def test_other_channels_types_malformed_and_smaller_payloads_unchanged(self):
        large=struct.pack('<IHH',7,900,0)
        cases=[(False,3,3,large),(1,3,3,large),(True,4,3,large),(True,5,3,large),
               (True,0,3,large),(True,3,1,large),(True,3,5,large),
               (True,3,3,large[:-1]),(True,3,3,large+b'x'),
               (True,3,3,struct.pack('<IHH',7,900,1)),(True,3,3,struct.pack('<IHH',7,0,0)),
               (True,3,3,struct.pack('<IHH',7,480,0)),(True,3,3,struct.pack('<IHH',7,1,0)),
               (True,3,3,bytearray(large))]
        for console,channel,type_,payload in cases:
            calls=[]
            async def original(*args,**kwargs):calls.append((args,kwargs));return 'same'
            owner=SimpleNamespace(_console=console)
            self.assertEqual(await guard._wrap_request(original)(owner,channel,type_,payload,1.25,stream_id=99),'same')
            self.assertEqual(len(calls),1);self.assertIs(calls[0][0][3],payload)
            self.assertEqual(calls[0][0][4],1.25);self.assertEqual(calls[0][1],{'stream_id':99})

    async def test_original_exception_identity_propagates_without_retry(self):
        for error in (RuntimeError('original-error'),asyncio.CancelledError('original-cancel')):
            calls=[]
            async def original(*args,**kwargs):calls.append(args);raise error
            try:await guard._wrap_request(original)(SimpleNamespace(_console=True),3,3,struct.pack('<IHH',0,900,0),7,stream_id=4)
            except BaseException as observed:self.assertIs(observed,error)
            else:self.fail('exception was swallowed')
            self.assertEqual(len(calls),1)


class LauncherTests(unittest.TestCase):
    def test_default_plan_no_gateway_serial_import_or_secret_echo(self):
        code='''import runpy,sys
def audit(event,args):
 if event=="import" and (args[0].startswith("iris_gateway") or args[0]=="serial" or args[0].startswith("serial.")):
  raise AssertionError("Plan-only imported Gateway/serial")
sys.addaudithook(audit)
sys.argv=sys.argv[1:]
runpy.run_path(sys.argv[0],run_name="__main__")
'''
        result=subprocess.run([sys.executable,'-c',code,str(ROOT/'tools/gateway_serial_screen_safe.py'),
            '--','web','--uart','/never-open','--admin-token','synthetic-never-print'],capture_output=True,text=True,timeout=5)
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertNotIn('synthetic-never-print',result.stdout+result.stderr)
        plan=json.loads(result.stdout);self.assertFalse(plan['execute']);self.assertFalse(plan['Gateway_imported'])
        self.assertEqual(plan['console_screen_read_maximum'],480)

    def test_source_sha_and_import_path_unknown_method_fail_closed(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)
            for relative in guard.PINNED_SHA256:
                path=root/relative;path.parent.mkdir(parents=True,exist_ok=True)
                path.write_bytes((guard.DEFAULT_SDK_TOOLS/relative).read_bytes())
            guard.verify_sources(root)
            (root/'iris_gateway/session.py').write_text('changed')
            with self.assertRaisesRegex(RuntimeError,'SDK SHA guard rejected'):guard.verify_sources(root)
        with patch.object(session_module,'__file__','/unknown/session.py'):
            with self.assertRaisesRegex(RuntimeError,'another source'):guard.install_guard(guard.DEFAULT_SDK_TOOLS)
        async def wrong(*args,**kwargs):return None
        with patch.object(DeviceSession,'_request_unlocked',wrong):
            with self.assertRaisesRegex(RuntimeError,'guard identity changed'):guard.install_guard(guard.DEFAULT_SDK_TOOLS)
        with patch.object(DeviceSession,'screenshot',wrong):
            with self.assertRaisesRegex(RuntimeError,'unknown replacement'):guard.install_guard(guard.DEFAULT_SDK_TOOLS)
        with patch.object(guard,'LEGACY_SHA256','0'*64):
            with self.assertRaisesRegex(RuntimeError,'serial launcher SHA'):guard.verify_sources(guard.DEFAULT_SDK_TOOLS)

    def test_idempotence_reuses_exact_old_serial_guard(self):
        before=DeviceSession._request_unlocked
        result=guard.install_guard(guard.DEFAULT_SDK_TOOLS)
        self.assertTrue(result['already_installed']);self.assertIs(DeviceSession._request_unlocked,before)
        self.assertIs(SerialLink.write,guard._legacy_guard().safe_serial_write)
        self.assertIs(DeviceSession.screenshot,ORIGINAL_SCREENSHOT)
        self.assertEqual(hashlib.sha256(guard.LEGACY.read_bytes()).hexdigest(),guard.LEGACY_SHA256)

    def test_execute_branch_only_with_stubbed_entry_and_exact_args(self):
        forwarded=['web','--uart','/never-open','--admin-token','synthetic-private-token']
        with patch.object(guard,'install_guard',return_value={}) as installed,patch.object(guard.runpy,'run_path') as entry,patch.object(sys,'argv',['synthetic-launcher.py']):
            self.assertEqual(guard.main(['--execute','--',*forwarded]),0)
            installed.assert_called_once_with(guard.DEFAULT_SDK_TOOLS)
            entry.assert_called_once_with(str(guard.DEFAULT_SDK_TOOLS/'esp_iris.py'),run_name='__main__')
            self.assertEqual(sys.argv,[str(guard.DEFAULT_SDK_TOOLS/'esp_iris.py'),*forwarded])
        with patch.object(guard,'install_guard') as installed,patch.object(guard.runpy,'run_path') as entry:
            with self.assertRaises(SystemExit):guard.main(['--execute','--','status'])
            installed.assert_not_called();entry.assert_not_called()


if __name__=='__main__':
    out=None
    if '--out' in sys.argv:
        index=sys.argv.index('--out');out=Path(sys.argv[index+1]).resolve();del sys.argv[index:index+2]
        out.mkdir(parents=True,exist_ok=False)
    program=unittest.main(verbosity=2,exit=False)
    if out is not None:
        pins=guard.verify_sources(guard.DEFAULT_SDK_TOOLS)
        files=[ROOT/'tools/gateway_serial_screen_safe.py',Path(__file__)]
        report={'status':'PASS' if program.result.wasSuccessful() else 'FAIL','tests':program.result.testsRun,
                'hardware_IO':False,'gateway_cli_started':False,'shared_or_firmware_edits':False,
                'source_sha256':{str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in files},
                'unchanged_source_pins':pins,'actual_sdk_screenshot_method_unchanged':DeviceSession.screenshot is ORIGINAL_SCREENSHOT,
                'legacy_serial_write_reused':SerialLink.write is guard._legacy_guard().safe_serial_write,
                'synthetic_evidence':EVIDENCE}
        (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    raise SystemExit(not program.result.wasSuccessful())
