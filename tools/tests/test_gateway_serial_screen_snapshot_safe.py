#!/usr/bin/env python3
"""Actual pinned SDK screenshot/request bodies with a sequential-cursor peer."""
from __future__ import annotations

import asyncio
import contextlib
import hashlib
import importlib.util
import io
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
OUTPUT = None
if '--out' in sys.argv:
    position = sys.argv.index('--out')
    OUTPUT = Path(sys.argv[position + 1]).resolve()
    del sys.argv[position:position + 2]
    OUTPUT.mkdir(parents=True, exist_ok=False)
TEMPORARY = tempfile.TemporaryDirectory(prefix='screen-new-snapshot-native-') if OUTPUT is None else None
EVIDENCE_ROOT = (OUTPUT if OUTPUT else Path(TEMPORARY.name)) / 'fake-runtime'
spec = importlib.util.spec_from_file_location('gateway_serial_screen_snapshot_safe', ROOT / 'tools/gateway_serial_screen_snapshot_safe.py')
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)
guard.verify_sources(guard.DEFAULT_SDK_TOOLS)
sys.path.insert(0, str(guard.DEFAULT_SDK_TOOLS))
from iris_gateway import session as sdk
from iris_gateway import media as media_module
from iris_gateway.link import SerialLink
from iris_gateway.media import encode_media_image
from iris_gateway.protocol import Channel, ControlType, Frame, MediaType, ProtocolError
from iris_gateway.state_machine import SessionState

DeviceSession = sdk.DeviceSession
ORIGINAL_SCREENSHOT = DeviceSession.screenshot
ORIGINAL_REQUEST = DeviceSession._request_unlocked
INSTALL = guard.install_guard(guard.DEFAULT_SDK_TOOLS, EVIDENCE_ROOT)
FIRST = b'\xff\xd8' + bytes((x * 13 + 9) & 255 for x in range(3503)) + b'FIRST\xff\xd9'
SECOND = b'\xff\xd8' + bytes((x * 79 + 31) & 255 for x in range(5097)) + b'SECOND\xff\xd9'
REAL_WAIT_FOR = asyncio.wait_for
EVIDENCE = {}


async def bounded_native_wait(awaitable, timeout):
    # Retain the production timeout argument in the real request trace; only
    # the fake's unanswered Futures use a short native test wait.
    return await REAL_WAIT_FOR(awaitable, min(timeout, .008))


class CursorPeer:
    """Pinned C rule: offset == received; consume before attempting DATA send."""
    def __init__(self, faults=None, *, console=True, partial=None):
        self.session = object.__new__(DeviceSession)
        self.session._console = console
        self.session._closed = False
        self.session._binding_generation = 0
        self.session.capture_only = False
        self.session._release_waiter = None
        self.session._ready = asyncio.Event(); self.session._ready.set()
        self.session._request_lock = asyncio.Lock()
        self.session._pending = {}
        self.session._request_id = 0
        self.session._reopen_session_id = None
        self.session._reopen_requested = False
        self.session.state = SessionState.READY
        self.session.info = SimpleNamespace(device_id='synthetic-host', boot_id=101, session_id=202,
            firmware_sha256='a' * 64, max_payload=4000, endpoint='uart:/never-open')
        self.session.link = SimpleNamespace(endpoint='uart:/never-open', _closing=False,
                                            _serial=SimpleNamespace(is_open=True))
        self.session._send = self.send
        self.faults = faults or {}
        self.partial = partial
        self.calls = []
        self.attempt = 0
        self.active = False
        self.received = 0
        self.crc = 0
        self.read_number = 0
        self.current_data = b''
        self.stream = 0
        self.invalid_offsets = []

    async def send(self, channel, type_, payload=b'', *, request_id=0, stream_id=0, **kwargs):
        call = {'channel': int(channel), 'type': int(type_), 'payload': payload,
                'request_id': request_id, 'stream_id': stream_id}
        self.calls.append(call)
        future = self.session._pending[request_id]
        if channel != Channel.SCREEN:
            future.set_result(Frame(channel, type_, session_id=202, request_id=request_id, payload=b'unchanged'))
            return
        if type_ == MediaType.OPEN:
            if self.active:
                future.set_exception(sdk.DeviceError(0x103)); return
            self.attempt += 1
            self.active = True
            self.received = self.crc = self.read_number = 0
            self.current_data = FIRST if self.attempt == 1 else SECOND
            self.stream = request_id  # Exact firmware stream derivation.
            fault = self.faults.get((self.attempt, 'open'))
            if fault == 'timeout': return
            description = struct.pack('<HHHHIHH', 0, 0, 480, 480, 0, 3, 45)
            frame = Frame(channel, MediaType.OPENED, flags=9, session_id=202, request_id=request_id,
                          stream_id=self.stream, payload=description + struct.pack('<I', len(self.current_data)))
        elif type_ == MediaType.READ:
            offset, maximum, reserved = struct.unpack('<IHH', payload)
            if not self.active or stream_id != self.stream:
                future.set_exception(sdk.DeviceError(0x103)); return
            if offset != self.received or offset >= len(self.current_data) or not maximum or reserved:
                self.invalid_offsets.append((offset, self.received))
                future.set_exception(sdk.DeviceError(0x102)); return
            self.read_number += 1
            fault = self.faults.get((self.attempt, self.read_number))
            if fault == 'device-error':
                future.set_exception(sdk.DeviceError(0x103)); return
            if fault == 'cancel': raise asyncio.CancelledError('synthetic cancellation')
            take = min(maximum, self.partial or maximum, len(self.current_data) - offset)
            chunk = self.current_data[offset:offset + take]
            self.received += take
            self.crc = zlib.crc32(chunk, self.crc)
            # The cursor/CRC update occurs before queueing the response in C.
            if fault and (fault == 'timeout' or fault.startswith('identity:')):
                if fault.startswith('identity:'): self.change_identity(fault.split(':', 1)[1])
                return
            finished = self.received == len(self.current_data)
            if fault == 'premature-eof': finished = True
            if fault == 'missing-eof': finished = False
            body = struct.pack('<II', offset, len(self.current_data)) + chunk
            if finished: body += struct.pack('<I', self.crc ^ int(fault == 'crc'))
            frame = Frame(channel, MediaType.DATA, flags=17 if finished else 1,
                          session_id=202, request_id=request_id, stream_id=stream_id, payload=body)
            if fault == 'bad-frame': frame.type = MediaType.OPENED
            if fault == 'short-frame': frame.payload = b'bad'
        elif type_ == MediaType.CLOSE:
            fault = self.faults.get((self.attempt, 'close'))
            self.active = False  # Firmware releases before queueing CLOSE ACK.
            if fault and fault.startswith('identity:'): self.change_identity(fault.split(':', 1)[1])
            if fault == 'timeout': return
            if fault == 'device-error': future.set_exception(sdk.DeviceError(0x103)); return
            frame = Frame(channel, MediaType.CLOSE, flags=17, session_id=202,
                          request_id=request_id, stream_id=stream_id)
            if fault == 'wrong-flags': frame.flags = 1
            if fault == 'wrong-type': frame.type = MediaType.DATA
            if fault == 'wrong-stream': frame.stream_id += 1
            if fault == 'zero-request': frame.request_id = 0
        else:
            raise AssertionError('Unexpected SCREEN operation')
        future.set_result(frame)

    def change_identity(self, change):
        if change == 'boot': self.session.info.boot_id += 1
        elif change == 'session': self.session.info.session_id += 1
        elif change == 'device': self.session.info.device_id += '-changed'
        elif change == 'firmware': self.session.info.firmware_sha256 = 'b' * 64
        elif change == 'info': self.session.info = SimpleNamespace(**vars(self.session.info))
        elif change == 'link': self.session.link = SimpleNamespace(**vars(self.session.link))
        elif change == 'endpoint': self.session.link.endpoint += '-changed'
        elif change == 'closing': self.session.link._closing = True
        elif change == 'serial-closed': self.session.link._serial.is_open = False
        elif change == 'closed': self.session._closed = True
        elif change == 'not-ready': self.session.state = SessionState.NEGOTIATING
        elif change == 'ready-clear': self.session._ready.clear()
        elif change == 'reopening': self.session._reopen_requested = True
        elif change == 'binding-gen': self.session._binding_generation += 1
        elif change == 'capture-only': self.session.capture_only = True
        else: raise AssertionError(change)

    def operations(self, type_):
        return [value for value in self.calls if value['channel'] == 3 and value['type'] == type_]

    async def screenshot(self):
        with patch.object(asyncio, 'wait_for', bounded_native_wait), contextlib.redirect_stderr(io.StringIO()):
            return await self.session.screenshot({'quality': 45})


def manifest_for(metadata):
    return EVIDENCE_ROOT / f"screenshot-{metadata['project_snapshot_evidence_id']:06d}" / 'manifest.json'


class SnapshotTests(unittest.IsolatedAsyncioTestCase):
    async def test_first_success_once_exact_hash_and_original_close(self):
        peer = CursorPeer()
        metadata, data = await peer.screenshot()
        self.assertEqual(data, FIRST)
        self.assertEqual(metadata['project_snapshot_attempts'], 1)
        self.assertEqual(metadata['project_recovered_new_snapshot'], 0)
        self.assertEqual(len(peer.operations(1)), 1); self.assertEqual(len(peer.operations(5)), 1)
        self.assertEqual([struct.unpack('<IHH', x['payload'])[0] for x in peer.operations(3)], list(range(0, len(FIRST), 480)))
        self.assertEqual(encode_media_image(metadata, data).description['project_snapshot_attempts'], 1)
        self.assertIsNone(guard._context.get())

    async def test_consumed_lost_DATA_new_OPEN_returns_entire_second_snapshot(self):
        peer = CursorPeer({(1, 3): 'timeout'})
        metadata, data = await peer.screenshot()
        self.assertEqual(data, SECOND); self.assertNotEqual(data, FIRST)
        self.assertEqual(hashlib.sha256(data).hexdigest(), hashlib.sha256(SECOND).hexdigest())
        self.assertEqual(metadata['project_recovered_new_snapshot'], 1)
        self.assertEqual(metadata['project_snapshot_attempts'], 2)
        self.assertEqual(metadata['project_snapshot_close_ack'], 1)
        self.assertEqual(encode_media_image(metadata, data).description['project_recovered_new_snapshot'], 1)
        opens = peer.operations(1); closes = peer.operations(5)
        self.assertEqual(len(opens), 2); self.assertEqual(len(closes), 2)
        self.assertEqual(opens[0]['payload'], opens[1]['payload'])
        self.assertNotEqual(closes[0]['stream_id'], closes[1]['stream_id'])
        self.assertEqual(len({x['request_id'] for x in peer.calls}), len(peer.calls))
        self.assertFalse(peer.invalid_offsets, 'No same-offset retransmission allowed')
        self.assertFalse(peer.session._pending)
        path = manifest_for(metadata); report = json.loads(path.read_text())
        self.assertEqual(report['status'], 'recovered-new-snapshot')
        self.assertEqual((path.parent / report['attempts'][0]['unverified_prefix_file']).read_bytes(), FIRST[:960])
        self.assertEqual((path.parent / report['attempts'][1]['sdk_validated_complete_file']).read_bytes(), SECOND)
        self.assertEqual(report['attempts'][0]['error_type'], 'TimeoutError')
        self.assertTrue(all(a['close_ack'] for a in report['attempts']))
        for line in (path.parent / 'screen-requests.jsonl').read_text().splitlines():
            event = json.loads(line)
            if 'response' in event:
                response = event['response']; raw = (path.parent / f"attempt-{event['attempt']}.response-payloads.bin").read_bytes()
                payload = raw[response['payload_offset']:response['payload_offset'] + response['payload_bytes']]
                self.assertEqual(hashlib.sha256(payload).hexdigest(), response['payload_sha256'])
            if event['type'] == 3: self.assertTrue(0 < event['wire_maximum'] <= 480)
        EVIDENCE['recovery'] = {'manifest': str(path), 'first_prefix_bytes': 960, 'returned': 'SECOND_ONLY',
            'sha256': hashlib.sha256(data).hexdigest(), 'opens': 2, 'closes': 2, 'same_offset_retransmits': 0}

    async def test_same_offset_negative_matches_pinned_cursor_contract(self):
        peer = CursorPeer({(1, 1): 'timeout'})
        with patch.object(asyncio, 'wait_for', bounded_native_wait):
            opened = await peer.session._request(3, 1, struct.pack('<HHHHIHH', 0, 0, 480, 480, 0, 3, 45))
            read = struct.pack('<IHH', 0, 480, 0)
            with self.assertRaises(TimeoutError): await peer.session._request(3, 3, read, stream_id=opened.stream_id)
            with self.assertRaises(sdk.DeviceError) as result: await peer.session._request(3, 3, read, stream_id=opened.stream_id)
            self.assertEqual(result.exception.code, 0x102)
            await peer.session._request(3, 5, stream_id=opened.stream_id)
        self.assertEqual(peer.invalid_offsets, [(0, 480)])
        EVIDENCE['same-offset-negative'] = {'old_offset': 0, 'cursor_after_lost_DATA': 480, 'device_error': 'ESP_ERR_INVALID_ARG'}

    async def test_without_new_wrapper_is_effective_negative(self):
        peer = CursorPeer({(1, 3): 'timeout'})
        with patch.object(DeviceSession, 'screenshot', ORIGINAL_SCREENSHOT):
            with self.assertRaises(TimeoutError): await peer.screenshot()
        self.assertEqual(len(peer.operations(1)), 1); self.assertEqual(len(peer.operations(5)), 1)
        EVIDENCE['without-wrapper-negative'] = {'timeout_propagated': True, 'opens': 1, 'closes': 1}

    async def test_second_timeout_exhausts_whole_call_budget(self):
        peer = CursorPeer({(1, 3): 'timeout', (2, 2): 'timeout'})
        with self.assertRaises(TimeoutError): await peer.screenshot()
        self.assertEqual(len(peer.operations(1)), 2); self.assertEqual(len(peer.operations(5)), 2)
        self.assertIsNone(guard._context.get()); self.assertFalse(peer.session._pending)

    async def test_partial_chunks_are_kept_separate(self):
        peer = CursorPeer({(1, 4): 'timeout'}, partial=113)
        metadata, data = await peer.screenshot(); self.assertEqual(data, SECOND)
        path = manifest_for(metadata); report = json.loads(path.read_text())
        self.assertEqual((path.parent / report['attempts'][0]['unverified_prefix_file']).read_bytes(), FIRST[:339])
        second = [x for x in peer.operations(3) if x['stream_id'] == peer.operations(5)[1]['stream_id']]
        self.assertEqual([struct.unpack('<IHH', x['payload'])[0] for x in second], list(range(0, len(SECOND), 113)))

    async def test_open_timeout_no_new_snapshot_or_CLOSE(self):
        peer = CursorPeer({(1, 'open'): 'timeout'})
        with self.assertRaises(TimeoutError): await peer.screenshot()
        self.assertEqual(len(peer.operations(1)), 1); self.assertEqual(len(peer.operations(5)), 0)

    async def test_first_close_error_or_unacknowledged_response_blocks_new_OPEN(self):
        for close in ('timeout', 'device-error', 'wrong-flags', 'wrong-type', 'wrong-stream', 'zero-request'):
            with self.subTest(close=close):
                peer = CursorPeer({(1, 2): 'timeout', (1, 'close'): close})
                with self.assertRaises(TimeoutError): await peer.screenshot()
                self.assertEqual(len(peer.operations(1)), 1); self.assertEqual(len(peer.operations(5)), 1)

    async def test_original_CRC_EOF_frame_and_DeviceError_checks_no_new_snapshot(self):
        modes = ('crc', 'missing-eof', 'premature-eof', 'bad-frame', 'short-frame', 'device-error')
        for mode in modes:
            with self.subTest(mode=mode):
                read = (len(FIRST) + 479) // 480 if mode in ('crc', 'missing-eof') else 1
                peer = CursorPeer({(1, read): mode})
                with self.assertRaises((ProtocolError, sdk.DeviceError)): await peer.screenshot()
                self.assertEqual(len(peer.operations(1)), 1); self.assertEqual(len(peer.operations(5)), 1)
        EVIDENCE['retained-validator-negatives'] = list(modes)

    async def test_second_error_never_third_snapshot_and_second_close_error_propagates(self):
        for key, mode, error in [((2, 1), 'device-error', sdk.DeviceError), ((2, 1), 'bad-frame', ProtocolError),
                                 ((2, 'open'), 'timeout', TimeoutError), ((2, 'close'), 'timeout', TimeoutError)]:
            with self.subTest(mode=mode, key=key):
                peer = CursorPeer({(1, 2): 'timeout', key: mode})
                with self.assertRaises(error): await peer.screenshot()
                self.assertEqual(len(peer.operations(1)), 2)
                self.assertLessEqual(len(peer.operations(5)), 2)

    async def test_cancel_no_retry_and_context_reset(self):
        peer = CursorPeer({(1, 2): 'cancel'})
        with self.assertRaises(asyncio.CancelledError): await peer.screenshot()
        self.assertEqual(len(peer.operations(1)), 1); self.assertEqual(len(peer.operations(5)), 1)
        self.assertIsNone(guard._context.get())

    async def test_evidence_timeout_is_not_a_wire_timeout_and_lost_close_journal_blocks_recovery(self):
        original = guard._Attempt.journal
        for phase in (3, 5):
            with self.subTest(phase=phase):
                def failed_journal(attempt, event):
                    if event['type'] == phase: raise TimeoutError('synthetic evidence filesystem failure')
                    return original(attempt, event)
                peer = CursorPeer({(1, 2): 'timeout'} if phase == 5 else {})
                with patch.object(guard._Attempt, 'journal', failed_journal):
                    with self.assertRaises(TimeoutError): await peer.screenshot()
                self.assertEqual(len(peer.operations(1)), 1)
                self.assertIsNone(guard._context.get())

    async def test_identity_changes_during_second_close_no_return_or_third_OPEN(self):
        peer = CursorPeer({(1, 2): 'timeout', (2, 'close'): 'identity:boot'})
        with self.assertRaises(ConnectionError): await peer.screenshot()
        self.assertEqual(len(peer.operations(1)), 2); self.assertEqual(len(peer.operations(5)), 2)

    async def test_second_success_with_lost_close_evidence_fails_closed(self):
        original = guard._Attempt.journal
        def failed_journal(attempt, event):
            if attempt.number == 2 and event['type'] == 5: raise OSError('synthetic evidence failure')
            return original(attempt, event)
        peer = CursorPeer({(1, 2): 'timeout'})
        with patch.object(guard._Attempt, 'journal', failed_journal):
            with self.assertRaisesRegex(RuntimeError, 'evidence is incomplete'): await peer.screenshot()
        self.assertEqual(len(peer.operations(1)), 2); self.assertEqual(len(peer.operations(5)), 2)
        self.assertIsNone(guard._context.get())

    async def test_changed_identity_or_readiness_no_new_snapshot(self):
        modes = ('boot', 'session', 'device', 'firmware', 'info', 'link', 'endpoint', 'closing',
                 'serial-closed', 'closed', 'not-ready', 'ready-clear', 'reopening',
                 'binding-gen', 'capture-only')
        for mode in modes:
            with self.subTest(mode=mode):
                peer = CursorPeer({(1, 2): 'identity:' + mode})
                with self.assertRaises(TimeoutError): await peer.screenshot()
                self.assertEqual(len(peer.operations(1)), 1)
                self.assertIsNone(guard._context.get())
        EVIDENCE['identity-negatives'] = list(modes)

    async def test_nonconsole_unchanged_no_runtime_evidence(self):
        before = set(EVIDENCE_ROOT.glob('*'))
        peer = CursorPeer({(1, 1): 'timeout'}, console=False)
        with self.assertRaises(TimeoutError): await peer.screenshot()
        self.assertEqual(len(peer.operations(1)), 1)
        self.assertEqual(struct.unpack('<IHH', peer.operations(3)[0]['payload'])[1], min(3936, len(FIRST)))
        self.assertEqual(set(EVIDENCE_ROOT.glob('*')), before)

    async def test_parallel_calls_have_independent_budget_and_context(self):
        peers = [CursorPeer({(1, 2): 'timeout'}), CursorPeer({(1, 3): 'timeout'})]
        with patch.object(asyncio, 'wait_for', bounded_native_wait), contextlib.redirect_stderr(io.StringIO()):
            results = await asyncio.gather(*(p.session.screenshot() for p in peers))
        self.assertTrue(all(data == SECOND for _, data in results))
        self.assertNotEqual(results[0][0]['project_snapshot_evidence_id'], results[1][0]['project_snapshot_evidence_id'])
        self.assertTrue(all(len(p.operations(1)) == 2 for p in peers))
        self.assertIsNone(guard._context.get())

    async def test_outside_scope_other_channels_and_errors_forward_once(self):
        for channel, type_ in [(0, 16), (0, 7), (4, 3), (5, 3), (3, 1), (3, 3), (3, 5)]:
            calls = []; error = TimeoutError('synthetic original error'); owner = object(); payload = b'unchanged'
            async def original(*args, **kwargs): calls.append((args, kwargs)); raise error
            with self.assertRaises(TimeoutError) as seen:
                await guard._wrap_request(original)(owner, channel, type_, payload, 7.25, stream_id=91)
            self.assertIs(seen.exception, error); self.assertEqual(len(calls), 1)
            self.assertEqual(calls[0], ((owner, channel, type_, payload, 7.25), {'stream_id': 91}))


class GuardTests(unittest.TestCase):
    def test_default_plan_no_import_IO_evidence_or_secret_echo(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'never-written'
            code = '''import runpy,sys
def audit(event,args):
 if event=="import" and (args[0].startswith("iris_gateway") or args[0]=="serial" or args[0].startswith("serial.")):
  raise AssertionError("Plan imported Gateway/serial")
 if event in ("socket.connect","subprocess.Popen"): raise AssertionError("Plan performed IO")
sys.addaudithook(audit)
sys.argv=sys.argv[1:]
runpy.run_path(sys.argv[0],run_name="__main__")
'''
            result = subprocess.run([sys.executable, '-c', code, str(ROOT / 'tools/gateway_serial_screen_snapshot_safe.py'),
                '--evidence-dir', str(path), '--', 'web', '--uart', '/never-open', '--admin-token', 'synthetic-private'],
                capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn('synthetic-private', result.stdout + result.stderr)
            self.assertFalse(path.exists()); self.assertFalse(json.loads(result.stdout)['Gateway_imported'])

    def test_source_SHA_import_path_and_unknown_methods_fail_closed(self):
        with patch.object(guard, 'SCREEN_GUARD_SHA256', '0' * 64):
            with self.assertRaisesRegex(RuntimeError, 'SCREEN480 launcher SHA'): guard.verify_sources(guard.DEFAULT_SDK_TOOLS)
        with patch.dict(guard.EXTRA_PINS, {'iris_gateway/state_machine.py': '0' * 64}):
            with self.assertRaisesRegex(RuntimeError, 'SDK SHA guard'): guard.verify_sources(guard.DEFAULT_SDK_TOOLS)
        with patch.object(sdk, '__file__', '/unknown/session.py'):
            with self.assertRaisesRegex(RuntimeError, 'another source'): guard.install_guard(guard.DEFAULT_SDK_TOOLS, EVIDENCE_ROOT)
        with patch.object(media_module, '__file__', '/unknown/media.py'):
            with self.assertRaisesRegex(RuntimeError, 'another source'): guard.install_guard(guard.DEFAULT_SDK_TOOLS, EVIDENCE_ROOT)
        async def wrong(*args, **kwargs): return None
        for method in ('screenshot', '_request_unlocked'):
            with patch.object(DeviceSession, method, wrong):
                with self.assertRaisesRegex(RuntimeError, 'guard identity'): guard.install_guard(guard.DEFAULT_SDK_TOOLS, EVIDENCE_ROOT)
        with self.assertRaisesRegex(RuntimeError, 'absolute'): guard.install_guard(guard.DEFAULT_SDK_TOOLS, Path('relative'))

    def test_idempotence_original_body_serial_and_guard_bytes_retained(self):
        screenshot, request = DeviceSession.screenshot, DeviceSession._request_unlocked
        result = guard.install_guard(guard.DEFAULT_SDK_TOOLS, EVIDENCE_ROOT)
        self.assertTrue(result['already_installed'])
        self.assertIs(DeviceSession.screenshot, screenshot); self.assertIs(DeviceSession._request_unlocked, request)
        self.assertIs(guard._original_screenshot, ORIGINAL_SCREENSHOT)
        self.assertIs(SerialLink.write, guard._screen_guard()._legacy_guard().safe_serial_write)
        self.assertEqual(hashlib.sha256(guard.SCREEN_GUARD.read_bytes()).hexdigest(), guard.SCREEN_GUARD_SHA256)
        with self.assertRaisesRegex(RuntimeError, 'evidence directory changed'):
            guard.install_guard(guard.DEFAULT_SDK_TOOLS, EVIDENCE_ROOT / 'other')

    def test_pinned_firmware_cursor_source_matches_peer_rule(self):
        path = guard.DEFAULT_SDK_TOOLS.parent / 'src/esp_iris_snapshot_control.inc'
        raw = path.read_bytes(); self.assertEqual(hashlib.sha256(raw).hexdigest(), 'e234e429296763e8e7817cc90b58695a77553b1948c91e59b090094d0ba36893')
        text = raw.decode(); start = text.index('if (header->type == ESP_IRIS_MEDIA_READ')
        end = text.index('if (header->type == ESP_IRIS_MEDIA_CLOSE', start)
        read = text[start:end]
        self.assertIn('offset != state->streams->capture.received', read)
        self.assertLess(read.index('capture.received += size'), read.index('iris_queue_frame('))
        self.assertLess(read.index('capture.crc32 = iris_crc32'), read.index('iris_queue_frame('))
        EVIDENCE['firmware_cursor_source'] = {'path': str(path), 'sha256': hashlib.sha256(raw).hexdigest()}

    def test_execute_only_stubbed_entry_requires_explicit_evidence_and_web(self):
        forwarded = ['web', '--uart', '/never-open', '--admin-token', 'synthetic-private']
        with patch.object(guard, 'install_guard') as install, patch.object(guard.runpy, 'run_path') as entry, patch.object(sys, 'argv', ['launcher']):
            self.assertEqual(guard.main(['--execute', '--evidence-dir', str(EVIDENCE_ROOT), '--', *forwarded]), 0)
            install.assert_called_once_with(guard.DEFAULT_SDK_TOOLS, EVIDENCE_ROOT)
            entry.assert_called_once_with(str(guard.DEFAULT_SDK_TOOLS / 'esp_iris.py'), run_name='__main__')
            self.assertEqual(sys.argv, [str(guard.DEFAULT_SDK_TOOLS / 'esp_iris.py'), *forwarded])
        with patch.object(guard, 'install_guard') as install:
            with self.assertRaises(SystemExit): guard.main(['--execute', '--', 'web'])
            install.assert_not_called()


if __name__ == '__main__':
    program = unittest.main(verbosity=2, exit=False)
    if OUTPUT:
        files = [ROOT / 'tools/gateway_serial_screen_snapshot_safe.py', Path(__file__)]
        report = {'status': 'PASS' if program.result.wasSuccessful() else 'FAIL', 'tests': program.result.testsRun,
            'hardware_IO': False, 'Gateway_CLI_started': False, 'actual_original_SDK_screenshot_called': True,
            'original_SDK_screenshot_body_unchanged': guard._original_screenshot is ORIGINAL_SCREENSHOT,
            'old_serial_and_SCREEN480_guards_reused': True,
            'source_sha256': {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in files},
            'pins': guard.verify_sources(guard.DEFAULT_SDK_TOOLS), 'evidence': EVIDENCE}
        (OUTPUT / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
    raise SystemExit(not program.result.wasSuccessful())
