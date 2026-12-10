#!/usr/bin/env python3
"""Opt-in HOST launcher with pinned serial writes and console SCREEN READ <=480.

Default is plan-only. No shared SDK file or already-running process is changed.
Only --execute starts the original Gateway web CLI in this process.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib
import importlib.util
import inspect
import json
import os
from pathlib import Path
import runpy
import struct
import sys
from types import CodeType
from typing import Any

PROJECT = Path(__file__).resolve().parents[1]
_VIBE_ROOT = Path(os.environ['ESP_MOSAICO_VIBE']).expanduser() if os.environ.get('ESP_MOSAICO_VIBE') else (PROJECT / '../../src/esp-mosaico-vibe')
DEFAULT_SDK_TOOLS = (_VIBE_ROOT / 'submodule/esp-mosaico-utils/ESP-Iris/components/esp_iris/tools').resolve()
LEGACY = PROJECT / 'tools/gateway_serial_safe.py'
LEGACY_SHA256 = 'ee35731b39ca96b2769b85829b17580fbda2ce055f92cfe25870a84d64c7b4b5'
GUARD_VERSION = 'console-screen-read-480/1'
MAXIMUM = 480
PINNED_SHA256 = {
    'iris_gateway/link.py': 'f83af7425809fc6dc7fe64271591eb32eda5f7c6e8f30d97ebbb3b2e29c12ea1',
    'iris_gateway/compat.py': '000a8b0efce1053103cea72814795b732e7980227697a8b5f125a84313bf93af',
    'esp_iris.py': '53153755e96b745013ac77be0caf53e0e4393b66dc8df6d350eb19f66400b56a',
    'iris_gateway/session.py': 'e3191570554e93ddd275f60a04730316a34402ce08b5031e2086a28ec16ed6eb',
    'iris_gateway/protocol.py': '11e50d61f10193c82e14e78d465906f0ab612fc304f7aa8ab58c4369542863c9',
    'iris_gateway/__init__.py': 'e22ad392a4ad1162c41d9ef068b5002855018dea48bf075fcfa81cf98a2a6d35',
}
_installed_request: Any = None
_original_request: Any = None


def verify_sources(tools: Path) -> dict[str, str]:
    """Read exact source pins without importing the SDK, serial, or Gateway CLI."""
    result = {}
    for relative, expected in PINNED_SHA256.items():
        try:
            actual = hashlib.sha256((tools / relative).read_bytes()).hexdigest()
        except OSError as exc:
            raise RuntimeError('Required pinned SDK source is unavailable: ' + relative) from exc
        if actual != expected:
            raise RuntimeError('SDK SHA guard rejected: ' + relative)
        result[relative] = actual
    try:
        actual = hashlib.sha256(LEGACY.read_bytes()).hexdigest()
    except OSError as exc:
        raise RuntimeError('Pinned project serial launcher is unavailable') from exc
    if actual != LEGACY_SHA256:
        raise RuntimeError('Project serial launcher SHA guard rejected')
    result['project/tools/gateway_serial_safe.py'] = actual
    return result


def _method_code(path: Path, name: str) -> CodeType:
    compiled = compile(path.read_bytes(), str(path), 'exec', dont_inherit=True, optimize=sys.flags.optimize)
    cls = next(item for item in compiled.co_consts if isinstance(item, CodeType) and item.co_name == 'DeviceSession')
    return next(item for item in cls.co_consts if isinstance(item, CodeType) and item.co_name == name)


def _require_method(method: Any, path: Path, name: str) -> None:
    if (not inspect.isfunction(method) or Path(inspect.getsourcefile(method) or '').resolve() != path or
            method.__code__ != _method_code(path, name)):
        raise RuntimeError('DeviceSession.' + name + ' has an unknown replacement')


def _wrap_request(original: Any) -> Any:
    async def capped_request_unlocked(self: Any, channel: int, type_: int, payload: bytes = b'',
                                      timeout: float = 3.0, *, stream_id: int = 0) -> Any:
        # Only the maximum field of a legal console SCREEN READ is changed.
        # The original method still owns readiness, request IDs, wait and cleanup.
        if getattr(self, '_console', False) is True and channel == 3 and type_ == 3 and isinstance(payload, bytes) and len(payload) == 8:
            _, maximum, reserved = struct.unpack('<IHH', payload)
            if reserved == 0 and maximum > MAXIMUM:
                payload = payload[:4] + struct.pack('<H', MAXIMUM) + payload[6:]
        return await original(self, channel, type_, payload, timeout, stream_id=stream_id)
    return capped_request_unlocked


def _legacy_guard() -> Any:
    name = '_usb_host_pinned_gateway_serial_safe'
    module = sys.modules.get(name)
    if module is None:
        spec = importlib.util.spec_from_file_location(name, LEGACY)
        if spec is None or spec.loader is None:
            raise RuntimeError('Cannot load the pinned project serial guard')
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        spec.loader.exec_module(module)
    if Path(module.__file__).resolve() != LEGACY:
        raise RuntimeError('Project serial guard module path changed')
    return module


def install_guard(tools: Path) -> dict[str, Any]:
    """Patch two methods only in this process; never start CLI or open a port."""
    global _installed_request, _original_request
    tools = tools.resolve()
    pins = verify_sources(tools)
    if str(tools) not in sys.path:
        sys.path.insert(0, str(tools))
    modules = {name: importlib.import_module(name) for name in
               ('iris_gateway', 'iris_gateway.link', 'iris_gateway.compat', 'iris_gateway.protocol', 'iris_gateway.session')}
    for name, module in modules.items():
        relative = 'iris_gateway/__init__.py' if name == 'iris_gateway' else name.replace('.', '/') + '.py'
        if Path(module.__file__).resolve() != tools / relative:
            raise RuntimeError('An Iris Gateway module from another source is already imported: ' + name)
    cls = modules['iris_gateway.session'].DeviceSession
    path = tools / 'iris_gateway/session.py'
    _require_method(cls.screenshot, path, 'screenshot')
    already = getattr(cls, '_project_console_screen_guard', None) == GUARD_VERSION
    if already:
        if cls._request_unlocked is not _installed_request or _original_request is None:
            raise RuntimeError('Console SCREEN READ guard identity changed')
        _require_method(_original_request, path, '_request_unlocked')
    else:
        _require_method(cls._request_unlocked, path, '_request_unlocked')
    protocol = modules['iris_gateway.protocol']
    if int(protocol.Channel.SCREEN) != 3 or int(protocol.MediaType.READ) != 3:
        raise RuntimeError('Pinned SCREEN READ identifiers changed')
    legacy = _legacy_guard()
    serial = legacy.install_guard(tools)
    if not already:
        _original_request = cls._request_unlocked
        _installed_request = _wrap_request(_original_request)
        cls._request_unlocked = _installed_request
        cls._project_console_screen_guard = GUARD_VERSION
    return {'guard': GUARD_VERSION, 'console_screen_read_maximum': MAXIMUM,
            'sdk_pins': pins, 'serial_guard': serial['guard'], 'already_installed': already,
            'screenshot_method_unchanged': True}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk-tools', type=Path, default=DEFAULT_SDK_TOOLS)
    parser.add_argument('--execute', action='store_true', help='Run the original Gateway web CLI in this process')
    parser.add_argument('gateway_args', nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    forwarded = args.gateway_args[1:] if args.gateway_args[:1] == ['--'] else args.gateway_args
    tools = args.sdk_tools.resolve()
    pins = verify_sources(tools)
    if not args.execute:
        # Arguments may include private tokens; do not echo them.
        print(json.dumps({'execute': False, 'guard': GUARD_VERSION, 'console_screen_read_maximum': MAXIMUM,
                          'sdk_pins': pins, 'requires_explicit_execute': True, 'Gateway_imported': False}, indent=2))
        return 0
    if not forwarded or forwarded[0] != 'web':
        parser.error('--execute requires the original web subcommand after --')
    install_guard(tools)
    entry = tools / 'esp_iris.py'
    sys.argv = [str(entry), *forwarded]
    runpy.run_path(str(entry), run_name='__main__')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
