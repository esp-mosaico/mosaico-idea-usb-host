#!/usr/bin/env python3
"""Opt-in project launcher for a pinned Iris Gateway serial cancellation guard.

Default is plan-only. This module does not import the Gateway CLI or serial.
Shared SDK/runtime files and already-running Gateway processes are untouched.
"""
from __future__ import annotations

import argparse
import asyncio
import contextvars
import hashlib
import importlib
import inspect
import json
import math
import os
from pathlib import Path
import runpy
import sys
from typing import Any

PROJECT = Path(__file__).resolve().parents[1]
_VIBE_ROOT = Path(os.environ['ESP_MOSAICO_VIBE']).expanduser() if os.environ.get('ESP_MOSAICO_VIBE') else (PROJECT / '../../src/esp-mosaico-vibe')
DEFAULT_SDK_TOOLS = (_VIBE_ROOT / 'submodule/esp-mosaico-utils/ESP-Iris/components/esp_iris/tools').resolve()
GUARD_VERSION = 'serial-cancel-join/1'
PINNED_SHA256 = {
    'iris_gateway/link.py': 'f83af7425809fc6dc7fe64271591eb32eda5f7c6e8f30d97ebbb3b2e29c12ea1',
    'iris_gateway/compat.py': '000a8b0efce1053103cea72814795b732e7980227697a8b5f125a84313bf93af',
    'esp_iris.py': '53153755e96b745013ac77be0caf53e0e4393b66dc8df6d350eb19f66400b56a',
}


def verify_sdk(tools: Path) -> dict[str, str]:
    """Read source pins without importing any Gateway/serial module."""
    result = {}
    for relative, expected in PINNED_SHA256.items():
        path = tools / relative
        try:
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
        except OSError as exc:
            raise RuntimeError('Required pinned SDK source is unavailable: ' + relative) from exc
        if digest != expected:
            raise RuntimeError('SDK SHA guard rejected: ' + relative)
        result[relative] = digest
    return result


async def safe_serial_write(self: Any, data: bytes) -> None:
    """Hold the actual SerialLink write lock until its native worker ends.

    A Future, not a child Task, owns executor completion. asyncio.run's normal
    shutdown cancels Tasks; it must not cancel the only handle to a worker
    already inside serial.write. Context propagation matches pinned to_thread.
    """
    async with self._write_lock:
        if self._closing or not self._serial.is_open:
            raise ConnectionError('ESP-Iris serial link is closed')
        timeout = getattr(self._serial, 'write_timeout', None)
        try:
            finite_timeout = timeout is not None and math.isfinite(float(timeout)) and float(timeout) >= 0
        except (TypeError, ValueError, OverflowError):
            finite_timeout = False
        if not finite_timeout:
            # Actual pinned SerialLink.open configures write_timeout=2. Refuse
            # an unbounded substitute before starting any native write.
            raise RuntimeError('Safe serial writes require a finite write_timeout')

        loop = asyncio.get_running_loop()
        context = contextvars.copy_context()
        pending = loop.run_in_executor(None, context.run, self._serial.write, data)
        cancellation: asyncio.CancelledError | None = None
        while not pending.done():
            try:
                # wait() leaves its input Future running if our Task is
                # cancelled. Unlike shield() on Python 3.14 it does not log
                # a native error separately after we preserve it as a cause.
                await asyncio.wait((pending,))
            except asyncio.CancelledError as exc:
                # Repeated cancel must not release the lock early. Once done,
                # result() below finishes without another cancellable await.
                if cancellation is None:
                    cancellation = exc

        try:
            written = pending.result()
            if written != len(data):
                raise OSError(f'short serial write: {written}/{len(data)}')
        except BaseException as error:
            if cancellation is not None:
                raise cancellation from error
            raise
        if cancellation is not None:
            raise cancellation


def install_guard(tools: Path) -> dict[str, Any]:
    """Patch only this process's pinned SerialLink.write; no files or ports."""
    tools = tools.resolve()
    pins = verify_sdk(tools)
    if str(tools) not in sys.path:
        sys.path.insert(0, str(tools))
    module = importlib.import_module('iris_gateway.link')
    if Path(module.__file__).resolve() != tools / 'iris_gateway/link.py':
        raise RuntimeError('An Iris Gateway module from another source is already imported')
    cls = module.SerialLink
    if getattr(cls, '_project_serial_cancel_guard', None) == GUARD_VERSION:
        if cls.write is not safe_serial_write:
            raise RuntimeError('Pinned SerialLink guard identity changed')
        return {'guard': GUARD_VERSION, 'sdk_pins': pins, 'already_installed': True}
    if Path(inspect.getsourcefile(cls.write) or '').resolve() != tools / 'iris_gateway/link.py':
        raise RuntimeError('SerialLink.write already has an unknown replacement')
    cls.write = safe_serial_write
    cls._project_serial_cancel_guard = GUARD_VERSION
    return {'guard': GUARD_VERSION, 'sdk_pins': pins, 'already_installed': False}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk-tools', type=Path, default=DEFAULT_SDK_TOOLS)
    parser.add_argument('--execute', action='store_true', help='Run the original Gateway web CLI in this process')
    parser.add_argument('gateway_args', nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    forwarded = args.gateway_args[1:] if args.gateway_args[:1] == ['--'] else args.gateway_args
    pins = verify_sdk(args.sdk_tools.resolve())
    if not args.execute:
        # Do not print forwarded arguments: they can contain private tokens.
        print(json.dumps({'execute': False, 'guard': GUARD_VERSION, 'sdk_pins': pins,
                          'requires_explicit_execute': True, 'Gateway_imported': False}, indent=2))
        return 0
    if not forwarded or forwarded[0] != 'web':
        parser.error('--execute requires the original web subcommand after --')
    install_guard(args.sdk_tools)
    # No argument/value logging here. The original CLI retains its own
    # startup/security contract and receives exactly the supplied arguments.
    entry = args.sdk_tools.resolve() / 'esp_iris.py'
    sys.argv = [str(entry), *forwarded]
    runpy.run_path(str(entry), run_name='__main__')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
