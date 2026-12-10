#!/usr/bin/env python3
"""Actual pinned SerialLink + fake writers. Never opens a port or Gateway."""
from __future__ import annotations

import asyncio
import contextvars
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import threading
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from serial import SerialException

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('gateway_serial_safe', ROOT/'tools/gateway_serial_safe.py')
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)
guard.verify_sdk(guard.DEFAULT_SDK_TOOLS)
sys.path.insert(0, str(guard.DEFAULT_SDK_TOOLS))
from iris_gateway.link import SerialLink

ORIGINAL_WRITE = SerialLink.write
CONTEXT = contextvars.ContextVar('safe_serial_test_context', default='unset')
A, B = b'iris @synthetic-first-record\r\n', b'iris @synthetic-second-record\r\n'


class FakeSerial:
    def __init__(self, *, block=False, result=None, error=None):
        self.is_open = True
        self.write_timeout = 2.0
        self.block = block
        self.result = result
        self.error = error
        self.started = threading.Event()
        self.finished = threading.Event()
        self.release = threading.Event()
        self.lock = threading.Lock()
        self.active = 0
        self.overlap = False
        self.closed_while_write = False
        self.writes = []
        self.wire = bytearray()
        self.events = []
        self.contexts = []

    def write(self, data):
        with self.lock:
            self.active += 1
            self.overlap |= self.active > 1
            self.writes.append(bytes(data))
            self.events.append('begin')
            self.contexts.append(CONTEXT.get())
            first = len(self.writes) == 1
            self.wire.extend(data[:5] if self.block and first else data)
        self.started.set()
        try:
            if self.block and first:
                if not self.release.wait(self.write_timeout):
                    raise TimeoutError('fake bounded serial write expired')
                with self.lock:
                    self.wire.extend(data[5:])
            if self.error is not None:
                raise self.error
            return len(data) if self.result is None else self.result
        finally:
            with self.lock:
                self.active -= 1
                self.events.append('end')
            self.finished.set()

    def cancel_read(self):
        pass

    def close(self):
        with self.lock:
            self.closed_while_write |= self.active != 0
            self.events.append('close')
            self.is_open = False


async def started(fake):
    if not await asyncio.to_thread(fake.started.wait, 1):
        raise AssertionError('fake writer never started')


async def turns(n=3):
    for _ in range(n):
        await asyncio.sleep(0)


class SerialGuardTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.loop_errors = []
        loop = asyncio.get_running_loop()
        previous = loop.get_exception_handler()
        loop.set_exception_handler(lambda _loop, context: self.loop_errors.append(context))
        self.addCleanup(loop.set_exception_handler, previous)

    async def asyncTearDown(self):
        await turns()
        self.assertEqual(self.loop_errors, [], 'Unexpected asynchronous worker error logging')

    async def make(self, **kwargs):
        fake = FakeSerial(**kwargs)
        link = SerialLink('/not-a-real-device', fake)
        self.addAsyncCleanup(link.close)
        return link, fake

    async def test_original_negative_releases_lock_and_interleaves(self):
        link, fake = await self.make(block=True)
        first = asyncio.create_task(ORIGINAL_WRITE(link, A))
        await started(fake)
        first.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await first
        self.assertFalse(link._write_lock.locked())
        await ORIGINAL_WRITE(link, B)
        self.assertTrue(fake.overlap, 'Original writer negative control did not expose overlap')
        fake.release.set()
        self.assertTrue(await asyncio.to_thread(fake.finished.wait, 1))
        # finished may have been set by B; wait for the paused A itself.
        deadline = time.monotonic()+1
        while fake.active and time.monotonic()<deadline:
            await asyncio.sleep(.001)
        self.assertEqual(bytes(fake.wire), A[:5]+B+A[5:])
        self.assertNotEqual(bytes(fake.wire), A+B)

    async def test_repeated_cancel_keeps_lock_and_wire_order(self):
        link, fake = await self.make(block=True)
        token = CONTEXT.set('first-writer-context')
        first = asyncio.create_task(guard.safe_serial_write(link, A))
        CONTEXT.reset(token)
        await started(fake)
        for _ in range(5):
            first.cancel(); await turns()
            self.assertFalse(first.done())
            self.assertTrue(link._write_lock.locked())
        second = asyncio.create_task(guard.safe_serial_write(link, B))
        await turns()
        self.assertEqual(fake.writes, [A])
        fake.release.set()
        with self.assertRaises(asyncio.CancelledError):
            await asyncio.wait_for(first, 1)
        await asyncio.wait_for(second, 1)
        self.assertFalse(fake.overlap)
        self.assertEqual(bytes(fake.wire), A+B)
        self.assertEqual(fake.contexts[0], 'first-writer-context')
        self.assertFalse(link._write_lock.locked())

    async def test_actual_close_waits_for_canceled_writer(self):
        link, fake = await self.make(block=True)
        first = asyncio.create_task(guard.safe_serial_write(link, A))
        await started(fake);first.cancel();await turns()
        close = asyncio.create_task(link.close())
        await turns()
        self.assertFalse(close.done())
        self.assertTrue(fake.is_open)
        self.assertTrue(link._closing)
        first.cancel();await turns()
        self.assertFalse(fake.closed_while_write)
        fake.release.set()
        with self.assertRaises(asyncio.CancelledError):
            await asyncio.wait_for(first, 1)
        await asyncio.wait_for(close, 1)
        self.assertEqual(fake.events, ['begin','end','close'])
        self.assertFalse(fake.closed_while_write)
        with self.assertRaisesRegex(ConnectionError, 'serial link is closed'):
            await guard.safe_serial_write(link, B)
        self.assertEqual(fake.writes, [A])

    async def test_canceled_close_and_retry_still_wait_for_writer(self):
        link, fake = await self.make(block=True)
        first = asyncio.create_task(guard.safe_serial_write(link, A))
        await started(fake)
        first.cancel()
        close = asyncio.create_task(link.close())
        await turns()
        close.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await close
        self.assertTrue(link._closing)
        self.assertTrue(link._write_lock.locked())
        retry = asyncio.create_task(link.close())
        await turns()
        self.assertFalse(retry.done())
        self.assertTrue(fake.is_open)
        fake.release.set()
        with self.assertRaises(asyncio.CancelledError):
            await asyncio.wait_for(first, 1)
        await asyncio.wait_for(retry, 1)
        self.assertEqual(fake.events, ['begin', 'end', 'close'])
        self.assertFalse(fake.closed_while_write)

    async def test_normal_complete_write(self):
        link, fake = await self.make()
        await guard.safe_serial_write(link, A)
        self.assertEqual(bytes(fake.wire), A)
        self.assertFalse(fake.overlap)

    async def test_actual_open_configures_bounded_timeout_with_fake_factory(self):
        parameters = {}
        fake = FakeSerial()
        fake.is_open = False
        fake.open = lambda: setattr(fake, 'is_open', True)

        def factory(**kwargs):
            parameters.update(kwargs)
            fake.write_timeout = kwargs['write_timeout']
            return fake

        # Invoke the real open method with an isolated fake serial module.
        # No OS descriptor is opened by this factory.
        with patch.dict(sys.modules, serial=SimpleNamespace(Serial=factory)):
            link = await SerialLink.open('/not-a-real-device', baudrate=115200)
        self.addAsyncCleanup(link.close)
        self.assertEqual(parameters['write_timeout'], 2)
        self.assertEqual(parameters['timeout'], .2)
        self.assertIsNone(parameters['port'])
        self.assertTrue(fake.is_open)
        await guard.safe_serial_write(link, A)
        self.assertEqual(bytes(fake.wire), A)

    async def test_error_and_partial_semantics(self):
        link, fake = await self.make(error=SerialException('injected serial failure'))
        with self.assertRaisesRegex(SerialException, 'injected serial failure') as caught:
            await guard.safe_serial_write(link, A)
        self.assertIs(caught.exception, fake.error)
        self.assertFalse(link._write_lock.locked())
        link, fake = await self.make(result=3)
        with self.assertRaisesRegex(OSError, f'short serial write: 3/{len(A)}'):
            await guard.safe_serial_write(link, A)

    async def test_cancel_retains_io_error_as_cause(self):
        link, fake = await self.make(block=True, error=OSError('late native failure'))
        task=asyncio.create_task(guard.safe_serial_write(link,A));await started(fake)
        task.cancel();await turns();fake.release.set()
        with self.assertRaises(asyncio.CancelledError) as caught:
            await asyncio.wait_for(task,1)
        self.assertIs(caught.exception.__cause__,fake.error)
        self.assertTrue(fake.finished.is_set())

    async def test_cancel_retains_short_write_as_cause(self):
        link,fake=await self.make(block=True,result=2)
        task=asyncio.create_task(guard.safe_serial_write(link,A));await started(fake)
        task.cancel();task.cancel();await turns();fake.release.set()
        with self.assertRaises(asyncio.CancelledError) as caught:
            await asyncio.wait_for(task,1)
        self.assertIsInstance(caught.exception.__cause__,OSError)
        self.assertEqual(str(caught.exception.__cause__),f'short serial write: 2/{len(A)}')

    async def test_finite_driver_timeout_ends_cancel_drain(self):
        link,fake=await self.make(block=True);fake.write_timeout=.03
        task=asyncio.create_task(guard.safe_serial_write(link,A));await started(fake)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError) as caught:
            await asyncio.wait_for(task,1)
        self.assertIsInstance(caught.exception.__cause__,TimeoutError)
        self.assertFalse(fake.active)
        self.assertFalse(link._write_lock.locked())

    async def test_unbounded_driver_rejected_before_io(self):
        for timeout in [None,float('inf'),float('nan'),-1]:
            link,fake=await self.make();fake.write_timeout=timeout
            with self.assertRaisesRegex(RuntimeError,'finite write_timeout'):
                await guard.safe_serial_write(link,A)
            self.assertEqual(fake.writes,[])

    async def test_zero_timeout_keeps_nonblocking_driver_semantics(self):
        link, fake = await self.make(result=0)
        fake.write_timeout = 0
        with self.assertRaisesRegex(OSError, f'short serial write: 0/{len(A)}'):
            await guard.safe_serial_write(link, A)
        self.assertEqual(fake.writes, [A])

    async def test_already_closed_link_never_starts_io(self):
        link, fake = await self.make()
        fake.is_open = False
        with self.assertRaisesRegex(ConnectionError, 'serial link is closed'):
            await guard.safe_serial_write(link, A)
        self.assertEqual(fake.writes, [])

    async def test_cancel_waiting_writer_never_starts_io(self):
        link,fake=await self.make(block=True)
        first=asyncio.create_task(guard.safe_serial_write(link,A));await started(fake)
        second=asyncio.create_task(guard.safe_serial_write(link,B));await turns();second.cancel()
        with self.assertRaises(asyncio.CancelledError):await second
        fake.release.set();await asyncio.wait_for(first,1)
        self.assertEqual(fake.writes,[A])


class LauncherTests(unittest.TestCase):
    def test_default_plan_does_not_import_gateway_or_open(self):
        # Fail before any target import runs, rather than trust a plan JSON
        # field to prove the Gateway/pyserial modules were not imported.
        code = '''import runpy, sys
def audit(event, args):
    if event == "import" and (args[0].startswith("iris_gateway") or args[0] == "serial" or args[0].startswith("serial.")):
        raise AssertionError("Plan-only attempted Gateway/serial import")
sys.addaudithook(audit)
sys.argv = sys.argv[1:]
runpy.run_path(sys.argv[0], run_name="__main__")
'''
        command=[sys.executable,'-c',code,str(ROOT/'tools/gateway_serial_safe.py'),'--','web','--uart','/never-open-this-port','--admin-token','synthetic-token-never-print']
        result=subprocess.run(command,capture_output=True,text=True,timeout=5)
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertNotIn('synthetic-token-never-print',result.stdout+result.stderr)
        plan=json.loads(result.stdout);self.assertFalse(plan['execute']);self.assertFalse(plan['Gateway_imported'])

    def test_pin_mismatch_fails_without_import(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            root=Path(d);(root/'iris_gateway').mkdir();(root/'iris_gateway/link.py').write_text('different source')
            with self.assertRaisesRegex(RuntimeError,'SDK SHA guard rejected'):
                guard.verify_sdk(root)

    def test_install_is_opt_in_and_idempotent(self):
        before=SerialLink.write
        try:
            first=guard.install_guard(guard.DEFAULT_SDK_TOOLS)
            second=guard.install_guard(guard.DEFAULT_SDK_TOOLS)
            self.assertFalse(first['already_installed']);self.assertTrue(second['already_installed'])
            self.assertIs(SerialLink.write,guard.safe_serial_write)
            self.assertEqual(SerialLink.close.__module__,'iris_gateway.link')
        finally:
            SerialLink.write=before
            del SerialLink._project_serial_cancel_guard

    def test_asyncio_run_shutdown_preserves_worker_ownership(self):
        fake=FakeSerial(block=True);holder={}
        async def entry():
            link=SerialLink('/not-a-real-device',fake);holder['link']=link
            task=asyncio.create_task(guard.safe_serial_write(link,A));holder['task']=task
            await started(fake)
            threading.Timer(.03,fake.release.set).start()
            # Returning cancels all Tasks, including the writer. Its executor
            # Future must survive until the native worker physically returns.
        asyncio.run(entry())
        self.assertTrue(holder['task'].cancelled())
        self.assertFalse(fake.active)
        self.assertEqual(bytes(fake.wire),A)
        self.assertFalse(holder['link']._write_lock.locked())
        asyncio.run(holder['link'].close())
        self.assertFalse(fake.closed_while_write)


if __name__=='__main__':
    unittest.main(verbosity=2)
