#!/usr/bin/env python3
"""Pinned SCREEN480 launcher: one new snapshot after an acknowledged close.

Default is plan-only. Runtime evidence and Gateway startup require --execute.
No sequential READ, RPC or product mutation is replayed.
"""
from __future__ import annotations

import argparse
import asyncio
import contextvars
import hashlib
import importlib
import importlib.util
import itertools
import json
import os
from pathlib import Path
import runpy
import struct
import sys
import time
from typing import Any

PROJECT = Path(__file__).resolve().parents[1]
_VIBE_ROOT = Path(os.environ['ESP_MOSAICO_VIBE']).expanduser() if os.environ.get('ESP_MOSAICO_VIBE') else (PROJECT / '../../src/esp-mosaico-vibe')
DEFAULT_SDK_TOOLS = (_VIBE_ROOT / 'submodule/esp-mosaico-utils/ESP-Iris/components/esp_iris/tools').resolve()
SCREEN_GUARD = PROJECT / 'tools/gateway_serial_screen_safe.py'
SCREEN_GUARD_SHA256 = 'cfd745411188b7012666dafb1c6be8693108e5e0cfda85b3c4c9afbeccc4e372'
EXTRA_PINS = {
    'iris_gateway/state_machine.py': 'f3f26f79c592fc1ec0446698bc8ecc75fa0b554bb195d0d885216ac488e316ab',
    'iris_gateway/device_info.py': 'b908cb3b5e344725dee8e3bea2fba668918bdcec57d3776ab312fbd31d38cc4d',
    'iris_gateway/media.py': '36ace5e447f513b3b35fb9464e885d295b6487f3ec37e9f646730d289e0dd0ec',
}
GUARD_VERSION = 'console-screen-new-snapshot-once/1'
_context: contextvars.ContextVar[Any] = contextvars.ContextVar('project_screen_snapshot_attempt', default=None)
_numbers = itertools.count(1)
_original_screenshot: Any = None
_original_request: Any = None
_installed_screenshot: Any = None
_installed_request: Any = None
_evidence_root: Path | None = None


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _screen_guard() -> Any:
    if _sha(SCREEN_GUARD.read_bytes()) != SCREEN_GUARD_SHA256:
        raise RuntimeError('Project SCREEN480 launcher SHA guard rejected')
    name = '_usb_host_pinned_gateway_screen480_safe'
    module = sys.modules.get(name)
    if module is None:
        spec = importlib.util.spec_from_file_location(name, SCREEN_GUARD)
        if spec is None or spec.loader is None:
            raise RuntimeError('Cannot load pinned SCREEN480 guard')
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        spec.loader.exec_module(module)
    if Path(module.__file__).resolve() != SCREEN_GUARD:
        raise RuntimeError('Project SCREEN480 guard module path changed')
    return module


def verify_sources(tools: Path) -> dict[str, str]:
    """Read original guards and source hashes without importing Gateway/serial."""
    pins = _screen_guard().verify_sources(tools)
    for name, expected in EXTRA_PINS.items():
        if _sha((tools / name).read_bytes()) != expected:
            raise RuntimeError('SDK SHA guard rejected: ' + name)
        pins[name] = expected
    pins['project/tools/gateway_serial_screen_safe.py'] = SCREEN_GUARD_SHA256
    return pins


def _identity(owner: Any) -> tuple[Any, ...]:
    info = getattr(owner, 'info', None)
    link = getattr(owner, 'link', None)
    return (info, link, *(getattr(info, key, None) for key in
            ('device_id', 'boot_id', 'session_id', 'firmware_sha256', 'max_payload', 'endpoint')),
            getattr(link, 'endpoint', None), getattr(owner, '_binding_generation', None))


def _same_identity(owner: Any, saved: tuple[Any, ...]) -> bool:
    now = _identity(owner)
    return now[0] is saved[0] and now[1] is saved[1] and now[2:] == saved[2:]


def _ready(owner: Any, ready_state: Any) -> bool:
    info = getattr(owner, 'info', None)
    link = getattr(owner, 'link', None)
    event = getattr(owner, '_ready', None)
    serial = getattr(link, '_serial', None)
    return (getattr(owner, '_console', None) is True and info is not None and link is not None and
            isinstance(getattr(info, 'boot_id', None), int) and isinstance(getattr(info, 'session_id', None), int) and
            isinstance(getattr(info, 'device_id', None), str) and isinstance(getattr(info, 'firmware_sha256', None), str) and
            getattr(owner, '_closed', None) is False and getattr(owner, 'capture_only', False) is False and
            getattr(owner, '_release_waiter', None) is None and getattr(owner, 'state', None) is ready_state and
            event is not None and event.is_set() and getattr(link, '_closing', False) is False and
            (serial is None or getattr(serial, 'is_open', None) is True) and
            getattr(owner, '_reopen_session_id', None) is None and getattr(owner, '_reopen_requested', False) is False)


def _json_file(path: Path, value: Any) -> None:
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(value, indent=2) + '\n')
    temporary.replace(path)


class _Attempt:
    def __init__(self, call: Any, number: int) -> None:
        self.call = call
        self.number = number
        self.stream: int | None = None
        self.read_timeout = False
        self.close_ack = False
        self.close_requests = 0
        self.close_error: BaseException | None = None
        self.identity_stable = True
        self.evidence_ok = True
        self.payload_file = call.path / f'attempt-{number}.response-payloads.bin'
        self.payload_file.touch(exist_ok=False)
        self.prefix_file = call.path / f'attempt-{number}.unverified-prefix.bin'
        self.prefix_file.touch(exist_ok=False)
        self.prefix_hash = hashlib.sha256()
        self.prefix_bytes = 0
        self.prefix_contiguous = True
        self.summary: dict[str, Any] = {'attempt': number, 'started_wall_ns': time.time_ns(),
                                      'response_payload_file': self.payload_file.name,
                                      'unverified_prefix_file': self.prefix_file.name}

    def journal(self, value: Any) -> None:
        with (self.call.path / 'screen-requests.jsonl').open('a') as output:
            output.write(json.dumps(value, separators=(',', ':')) + '\n')

    def observe(self, request: dict[str, Any], frame: Any) -> None:
        body = frame.payload
        position = self.payload_file.stat().st_size
        with self.payload_file.open('ab') as output:
            output.write(body)
        request['response'] = {name: int(getattr(frame, name)) for name in
                               ('channel', 'type', 'flags', 'session_id', 'request_id', 'stream_id', 'sequence')}
        request['response'].update(payload_offset=position, payload_bytes=len(body), payload_sha256=_sha(body))
        if request['type'] == 1:
            self.stream = frame.stream_id
        if request['type'] == 5:
            self.close_ack = (frame.channel == 3 and frame.type == 5 and frame.flags == 17 and
                              frame.stream_id == self.stream and frame.request_id != 0 and body == b'')
        if request['type'] == 3 and frame.type == 4 and len(body) >= 8:
            offset, _ = struct.unpack_from('<II', body)
            chunk = body[8:-4] if frame.flags & 16 else body[8:]
            if self.prefix_contiguous and offset == self.prefix_bytes and self.prefix_bytes + len(chunk) <= 16 * 1024 * 1024:
                with self.prefix_file.open('ab') as output:
                    output.write(chunk)
                self.prefix_hash.update(chunk)
                self.prefix_bytes += len(chunk)
            else:
                self.prefix_contiguous = False

    def finish(self, error: BaseException | None, result: Any = None) -> None:
        self.summary.update(finished_wall_ns=time.time_ns(), error_type=type(error).__name__ if error else None,
                            read_timeout=self.read_timeout, close_ack=self.close_ack, close_requests=self.close_requests,
                            close_error_type=type(self.close_error).__name__ if self.close_error else None,
                            evidence_ok=self.evidence_ok,
                            identity_stable=self.identity_stable, stream_id=self.stream,
                            unverified_prefix_bytes=self.prefix_bytes, unverified_prefix_sha256=self.prefix_hash.hexdigest(),
                            prefix_is_complete_validated_image=False,
                            response_payloads_sha256=_sha(self.payload_file.read_bytes()))
        if error is not None and isinstance(getattr(error, 'code', None), int):
            self.summary['device_error_code'] = error.code
        if result is not None:
            complete = self.call.path / f'attempt-{self.number}.sdk-validated-complete.bin'
            complete.write_bytes(result[1])
            self.summary.update(sdk_validated_complete_file=complete.name, sdk_validated_complete_bytes=len(result[1]),
                                sdk_validated_complete_sha256=_sha(result[1]))


class _Call:
    def __init__(self, owner: Any, root: Path, ready_state: Any) -> None:
        self.owner = owner
        self.task = asyncio.current_task()
        self.saved = _identity(owner)
        self.initially_ready = _ready(owner, ready_state)
        self.number = next(_numbers)
        self.path = root / f'screenshot-{self.number:06d}'
        self.path.mkdir(parents=True, exist_ok=False)
        self.attempts: list[_Attempt] = []
        self.current: _Attempt | None = None
        self.manifest: dict[str, Any] = {'schema': 'project-console-snapshot/v1', 'guard': GUARD_VERSION,
            'evidence_id': self.number, 'device_id': self.saved[2], 'boot_id': self.saved[3],
            'session_id': self.saved[4], 'firmware_sha256': self.saved[5],
            'status': 'running', 'maximum_original_screenshot_calls': 2, 'attempts': []}
        self.save()

    def save(self) -> None:
        self.manifest['attempts'] = [attempt.summary for attempt in self.attempts]
        _json_file(self.path / 'manifest.json', self.manifest)


def _wrap_request(original: Any) -> Any:
    async def observe_request(self: Any, channel: int, type_: int, payload: bytes = b'',
                              timeout: float = 3.0, *, stream_id: int = 0) -> Any:
        call = _context.get()
        if not (call is not None and call.owner is self and call.task is asyncio.current_task() and channel == 3 and type_ in (1, 3, 5)):
            return await original(self, channel, type_, payload, timeout, stream_id=stream_id)
        attempt = call.current
        request: dict[str, Any] = {'attempt': attempt.number, 'channel': int(channel), 'type': int(type_),
            'phase': {1: 'OPEN', 3: 'READ', 5: 'CLOSE'}[type_],
            'stream_id': stream_id, 'timeout_seconds': timeout, 'started_monotonic_ns': time.monotonic_ns(),
            'request_counter_before': self._request_id, 'request_payload_bytes': len(payload)}
        legal_read = type_ == 3 and isinstance(payload, bytes) and len(payload) == 8
        if legal_read:
            offset, maximum, reserved = struct.unpack('<IHH', payload)
            request.update(offset=offset, requested_maximum=maximum, wire_maximum=min(maximum, 480), reserved=reserved)
            legal_read = reserved == 0 and maximum > 0 and stream_id == attempt.stream and stream_id != 0
        if type_ == 5:
            attempt.close_requests += 1
        attempt.identity_stable &= _same_identity(self, call.saved)
        try:
            try:
                frame = await original(self, channel, type_, payload, timeout, stream_id=stream_id)
            except BaseException as error:
                request['error_type'] = type(error).__name__
                if isinstance(getattr(error, 'code', None), int):
                    request['device_error_code'] = error.code
                if legal_read and isinstance(error, TimeoutError):
                    attempt.read_timeout = True
                if type_ == 5:
                    attempt.close_error = error
                raise
            attempt.observe(request, frame)
            return frame  # The original SDK body retains all response checks.
        except BaseException:
            if 'error_type' not in request:
                attempt.evidence_ok = False
            raise
        finally:
            attempt.identity_stable &= _same_identity(self, call.saved)
            request.update(finished_monotonic_ns=time.monotonic_ns(), request_counter_after=self._request_id,
                           identity_stable=attempt.identity_stable)
            try:
                attempt.journal(request)
            except BaseException:
                attempt.evidence_ok = False
                raise
    return observe_request


def _wrap_screenshot(original: Any, root: Path, ready_state: Any) -> Any:
    async def new_snapshot_once(self: Any, description: dict[str, int] | None = None) -> Any:
        if getattr(self, '_console', None) is not True:
            return await original(self, description)
        call = _Call(self, root, ready_state)
        token = _context.set(call)
        try:
            for number in (1, 2):
                attempt = _Attempt(call, number)
                call.attempts.append(attempt)
                call.current = attempt
                call.save()
                try:
                    if number == 2 and not (_same_identity(self, call.saved) and _ready(self, ready_state)):
                        raise ConnectionError('Session changed before the new snapshot')
                    result = await original(self, description)
                except BaseException as error:
                    attempt.finish(error)
                    eligible = (number == 1 and isinstance(error, TimeoutError) and attempt.read_timeout and
                        attempt.close_ack and attempt.close_requests == 1 and attempt.identity_stable and attempt.evidence_ok and
                        call.initially_ready and _same_identity(self, call.saved) and _ready(self, ready_state))
                    call.manifest.update(status='first-read-timeout-closed-new-snapshot-next' if eligible else 'failed',
                                         last_error_type=type(error).__name__, retry_eligible=eligible)
                    call.save()  # Persist the first failure before any new OPEN.
                    if not eligible:
                        raise
                    print('SCREEN_NEW_SNAPSHOT ' + json.dumps({'event': 'first_read_timeout_closed',
                        'evidence_id': call.number, 'evidence_dir': str(call.path), 'first_stream': attempt.stream,
                        'close_ack': True, 'next_attempt': 2}, separators=(',', ':')), file=sys.stderr, flush=True)
                    continue
                attempt.finish(None, result)
                if not attempt.evidence_ok:
                    call.manifest.update(status='failed', last_error_type='response_evidence_incomplete')
                    call.save()
                    raise RuntimeError('Snapshot response evidence is incomplete')
                if number == 2 and not (attempt.identity_stable and _same_identity(self, call.saved) and _ready(self, ready_state)):
                    call.manifest.update(status='failed', last_error_type='session_changed_during_new_snapshot')
                    call.save()
                    raise ConnectionError('Session changed during the new snapshot')
                if number == 2 and not attempt.close_ack:
                    error = attempt.close_error or RuntimeError('New snapshot CLOSE was not acknowledged')
                    call.manifest.update(status='failed', last_error_type=type(error).__name__)
                    call.save()
                    raise error
                if number == 2 and attempt.stream == call.attempts[0].stream:
                    call.manifest.update(status='failed', last_error_type='reused_snapshot_stream')
                    call.save()
                    raise RuntimeError('New snapshot reused the first stream ID')
                call.manifest.update(status='recovered-new-snapshot' if number == 2 else 'first-attempt-success',
                                     returned_attempt=number, returned_sha256=_sha(result[1]),
                                     recovered_new_snapshot=number == 2)
                call.save()
                # Pinned encode_media_image int-casts all metadata except
                # transfer_path. Numeric flags survive its HTTP header path.
                return {**result[0], 'project_recovered_new_snapshot': int(number == 2),
                        'project_snapshot_attempts': number, 'project_snapshot_close_ack': int(attempt.close_ack),
                        'project_snapshot_evidence_id': call.number}, result[1]
            raise AssertionError('Unreachable screenshot attempt')
        finally:
            _context.reset(token)
    return new_snapshot_once


def install_guard(tools: Path, evidence_dir: Path) -> dict[str, Any]:
    """Install process-local wrappers; do not start CLI, open a port or capture."""
    global _original_screenshot, _original_request, _installed_screenshot, _installed_request, _evidence_root
    if not evidence_dir.is_absolute():
        raise RuntimeError('An explicit absolute evidence directory is required')
    root = evidence_dir.resolve()
    tools = tools.resolve()
    pins = verify_sources(tools)
    screen = _screen_guard()
    if str(tools) not in sys.path:
        sys.path.insert(0, str(tools))
    names = ('iris_gateway', 'iris_gateway.link', 'iris_gateway.compat', 'iris_gateway.protocol',
             'iris_gateway.session', 'iris_gateway.state_machine', 'iris_gateway.device_info', 'iris_gateway.media')
    modules = {name: importlib.import_module(name) for name in names}
    for name, module in modules.items():
        relative = 'iris_gateway/__init__.py' if name == 'iris_gateway' else name.replace('.', '/') + '.py'
        if Path(module.__file__).resolve() != tools / relative:
            raise RuntimeError('An Iris Gateway module from another source is already imported: ' + name)
    cls = modules['iris_gateway.session'].DeviceSession
    path = tools / 'iris_gateway/session.py'
    already = getattr(cls, '_project_console_snapshot_guard', None) == GUARD_VERSION
    if already:
        if (cls.screenshot is not _installed_screenshot or cls._request_unlocked is not _installed_request or
                _original_screenshot is None or _original_request is not screen._installed_request or
                _evidence_root != root or getattr(cls, '_project_console_screen_guard', None) != screen.GUARD_VERSION):
            raise RuntimeError('Console snapshot guard identity or evidence directory changed')
        screen._require_method(_original_screenshot, path, 'screenshot')
        screen._require_method(screen._original_request, path, '_request_unlocked')
        screen._legacy_guard().install_guard(tools)
    else:
        screen.install_guard(tools)
        _original_screenshot, _original_request = cls.screenshot, cls._request_unlocked
        _installed_screenshot = _wrap_screenshot(_original_screenshot, root, modules['iris_gateway.state_machine'].SessionState.READY)
        _installed_request = _wrap_request(_original_request)
        _evidence_root = root
        cls.screenshot, cls._request_unlocked = _installed_screenshot, _installed_request
        cls._project_console_snapshot_guard = GUARD_VERSION
    return {'guard': GUARD_VERSION, 'already_installed': already, 'console_screen_read_maximum': 480,
            'maximum_original_screenshot_calls': 2, 'original_screenshot_body_unchanged': True, 'sdk_pins': pins}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk-tools', type=Path, default=DEFAULT_SDK_TOOLS)
    parser.add_argument('--evidence-dir', type=Path)
    parser.add_argument('--execute', action='store_true')
    parser.add_argument('gateway_args', nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    forwarded = args.gateway_args[1:] if args.gateway_args[:1] == ['--'] else args.gateway_args
    tools = args.sdk_tools.resolve()
    pins = verify_sources(tools)
    if not args.execute:
        print(json.dumps({'execute': False, 'guard': GUARD_VERSION, 'sdk_pins': pins,
            'maximum_original_screenshot_calls': 2, 'requires_explicit_execute': True,
            'Gateway_imported': False, 'runtime_evidence_written': False}, indent=2))
        return 0
    if not forwarded or forwarded[0] != 'web' or args.evidence_dir is None or not args.evidence_dir.is_absolute():
        parser.error('--execute requires --evidence-dir /ABSOLUTE/PATH and the original web subcommand after --')
    install_guard(tools, args.evidence_dir)
    entry = tools / 'esp_iris.py'
    sys.argv = [str(entry), *forwarded]
    runpy.run_path(str(entry), run_name='__main__')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
