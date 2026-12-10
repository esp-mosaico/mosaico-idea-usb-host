#!/usr/bin/env python3
"""Reads USB Host's live state from a board over ESP-Iris, for the hardware checks.

  tools/usb_host_live.py DEVICE_ID ENDPOINT            one line: bus, battery, devices
  tools/usb_host_live.py DEVICE_ID ENDPOINT --watch S  a line every S seconds when it changes
  tools/usb_host_live.py DEVICE_ID ENDPOINT --heap     method 3: page, heap, boot marks
  tools/usb_host_live.py DEVICE_ID ENDPOINT --tasks    method 5: task states, audio engine step
  tools/usb_host_live.py DEVICE_ID ENDPOINT --tap X Y  touch the screen (method 1)
  tools/usb_host_live.py DEVICE_ID ENDPOINT --swipe X0 Y0 X1 Y1
  tools/usb_host_live.py DEVICE_ID ENDPOINT --test CMD method 6: "rec_start", "play R0001.wav", "list" ...
  tools/usb_host_live.py DEVICE_ID ENDPOINT --import-audio FILE --gateway URL
USB input without the device (method 2, from address --dev):
  --type TEXT          keyboard: types a-z, 0-9, space, ".,-" and "\\n" (Enter)
  --key USAGE          keyboard: press and release a HID usage (0x28 Enter, 0x29 Esc, 0x4F..0x52 arrows)
  --mouse DX DY BTN    mouse: one report (BTN bit0 left, bit1 right)
  --pad BTN            gamepad: press then release PAD_* bits (A=1, B=2, UP=0x2000, DOWN=0x4000, ...)

Live/input operations use `mosaico.py iris rpc`; audio import uses an existing Gateway over HTTP.
"""
import argparse
import base64
import http.client
import json
import os
import stat
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.dirname(HERE)
VIBE = os.path.abspath(os.path.expanduser(os.environ.get("ESP_MOSAICO_VIBE") or os.path.join(PROJECT, "..", "..", "src", "esp-mosaico-vibe")))
_MOSAICO_NEW = os.path.join(VIBE, "submodule", "esp-mosaico-utils", "mosaico-tools", "mosaico.py")
MOSAICO = _MOSAICO_NEW if os.path.isfile(_MOSAICO_NEW) else os.path.join(VIBE, "mosaico.py")
SERVICE = 0x1001

KINDS = ["none", "keyboard", "mouse", "gamepad", "camera", "audio", "drive", "midi", "hub", "other"]
SPEEDS = ["low", "full", "high"]
STATUS = ["ready", "starting", "unsupported", "error"]
REASONS = ["", "uac2", "no-mjpeg", "fs-only", "filesystem", "class", "power", "driver"]
CAM = ["none", "starting", "live", "error"]
DRIVE = ["none", "mounting", "ready", "unsupported", "error"]


TASK_STATES = ["running", "ready", "blocked", "suspended", "deleted", "invalid"]


def rpc_raw(device, endpoint, method, payload_hex=None):
    cmd = [sys.executable, MOSAICO, "--workspace", VIBE, "--json", "iris", "rpc", str(SERVICE), str(method),
           "--project", PROJECT, "--device-id", device, "--endpoint", endpoint]
    if payload_hex:
        cmd += ["--payload-hex", payload_hex]
    run = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    try:
        doc = json.loads(run.stdout)
    except ValueError:
        raise RuntimeError((run.stderr or run.stdout).strip()[-300:] or f"exit {run.returncode}") from None
    payload = (doc.get("response") or {}).get("payload_base64") or doc.get("payload_base64")
    if not payload:
        raise RuntimeError(doc.get("message") or doc.get("error") or "no payload")
    return base64.b64decode(payload)


def rpc(device, endpoint, method):
    return json.loads(rpc_raw(device, endpoint, method))


def pointer(device, endpoint, kind, x, y):
    """kind 0 down, 1 move, 2 up; the 12-byte message of the Gateway's input endpoint."""
    msg = bytes([kind, 0]) + int(x).to_bytes(2, "little") + int(y).to_bytes(2, "little") + bytes(6)
    rpc_raw(device, endpoint, 1, msg.hex())


def test(device, endpoint, cmd):
    return json.loads(rpc_raw(device, endpoint, 6, cmd.encode().hex()))


def _audio_http_json(gateway, path, body=None, timeout=5):
    data = None if body is None else json.dumps(body).encode()
    request = urllib.request.Request(gateway + path, data=data, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=timeout) as response:
        return json.load(response)


def import_audio(device, filename, gateway):
    """Stream one new NAND file through AUI1; uncertain writes are resolved by status."""
    if not gateway:
        raise RuntimeError("--gateway URL is required with --import-audio")
    address = urllib.parse.urlsplit(gateway)
    if address.scheme not in ("http", "https") or not address.netloc or address.query or address.fragment:
        raise RuntimeError("--gateway must be an HTTP(S) base URL")
    gateway = gateway.rstrip("/")
    format_id = {".wav": 1, ".opus": 2, ".ogg": 2, ".mp3": 3}.get(os.path.splitext(filename)[1].lower())
    if not format_id:
        raise RuntimeError("audio file must have a .wav, .opus, .ogg or .mp3 extension")
    target = _audio_http_json(gateway, "/v2/devices")
    board = next((entry for entry in target.get("devices", []) if entry.get("device_id") == device), None)
    if target.get("demo") or not board or not board.get("connected") or board.get("stale") or \
            board.get("firmware_mode") != "normal" or board.get("project_name") != "usb_host":
        raise RuntimeError("target must be a connected normal usb_host device")
    path = "/v2/devices/" + urllib.parse.quote(device, safe="") + "/rpc/raw"
    token, name = 0, ""
    with open(filename, "rb") as source:
        details = os.fstat(source.fileno())
        total = details.st_size
        if not stat.S_ISREG(details.st_mode) or not 0 < total <= 0xFFFFFFFF:
            raise RuntimeError("audio file must be a nonempty regular file of at most 4 GiB - 1 byte")
        crc, counted = 0, 0
        while True:
            chunk = source.read(64 * 1024)
            if not chunk:
                break
            counted += len(chunk)
            crc = zlib.crc32(chunk, crc)
        if counted != total:
            raise RuntimeError("audio file changed while computing CRC32")
        crc &= 0xFFFFFFFF
        source.seek(0)
        # The console link can spend two seconds on each bounded request.
        deadline = time.monotonic() + max(120, ((total + 479) // 480) * 3 + 30)

        def control(op, value):
            return struct.pack("<4sII", b"AUI1", op, value)

        def send(payload, until):
            remaining = until - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("audio import deadline exceeded")
            response = _audio_http_json(gateway, path, {
                "service_id": SERVICE, "method_id": 7,
                "payload_base64": base64.b64encode(payload).decode(), "deadline_ms": 2000,
            }, timeout=min(5, remaining))
            encoded = response.get("payload_base64")
            if not encoded:
                raise RuntimeError(response.get("message") or response.get("error") or "no import response")
            reply = json.loads(base64.b64decode(encoded, validate=True))
            if not isinstance(reply, dict) or not isinstance(reply.get("ok"), bool):
                raise RuntimeError("invalid import response")
            return reply

        def exchange(payload, query_token, until=deadline):
            recovered, accepted = False, None
            try:
                reply = send(payload, until)
            except urllib.error.HTTPError as err:
                if err.code < 500 and err.code not in (408, 429):
                    raise
                reply = None
            except (OSError, RuntimeError, ValueError, http.client.HTTPException):
                reply = None  # A lost reply never licenses another write.
            if reply is not None and reply.get("state") != "pending" and not reply.get("pending"):
                return reply, recovered, accepted
            if reply is not None:
                accepted = reply.get("accepted")
            while time.monotonic() < until:
                recovered = True
                time.sleep(min(0.05, max(0, until - time.monotonic())))
                try:
                    reply = send(control(4, query_token), until)
                except urllib.error.HTTPError as err:
                    if err.code < 500 and err.code not in (408, 429):
                        raise
                    continue
                except (OSError, RuntimeError, ValueError, http.client.HTTPException):
                    continue
                if reply.get("state") != "pending" and not reply.get("pending"):
                    return reply, recovered, accepted
            raise TimeoutError("audio import status deadline exceeded")

        def require_ok(reply):
            if not reply["ok"]:
                raise RuntimeError("audio import: " + str(reply.get("error") or reply.get("state") or "failed"))

        def matches(reply, expected_token=None, expected_name=None):
            value = reply.get("token")
            return isinstance(value, int) and not isinstance(value, bool) and 0 < value <= 0xFFFFFFFF and \
                (expected_token is None or value == expected_token) and reply.get("total") == total and \
                reply.get("format_id") == format_id and reply.get("expected_crc32") == crc and \
                isinstance(reply.get("offset"), int) and 0 <= reply["offset"] <= total and \
                isinstance(reply.get("name"), str) and \
                reply["name"].endswith({1: ".wav", 2: ".opus", 3: ".mp3"}[format_id]) and \
                (expected_name is None or reply["name"] == expected_name)

        def write_once(payload, wanted_state, wanted_offset, previous_offset):
            reply, recovered, _ = exchange(payload, token)
            while True:
                require_ok(reply)
                if not matches(reply, token, name):
                    raise RuntimeError("audio import transaction changed")
                if reply.get("state") == wanted_state and reply["offset"] == wanted_offset:
                    return reply
                if not recovered or reply.get("state") != "writing" or reply["offset"] != previous_offset:
                    raise RuntimeError("audio import returned an unexpected state or offset")
                # An unchanged offset does not prove that a write is not still in flight.
                time.sleep(min(0.05, max(0, deadline - time.monotonic())))
                reply, _, _ = exchange(control(4, token), token)

        try:
            before, _, _ = exchange(control(4, 0), 0)
            require_ok(before)
            if before.get("state") not in ("idle", "complete", "failed", "aborted", "expired"):
                raise RuntimeError("another audio import is active")
            previous_token = before.get("token")
            begin = struct.pack("<4sIIII", b"AUI1", 1, format_id, total, crc)
            reply, _, accepted = exchange(begin, 0)
            require_ok(reply)  # A busy reply's token belongs to someone else.
            if accepted is False or not matches(reply) or reply.get("token") == previous_token or \
                    reply.get("state") != "writing" or reply.get("offset") != 0:
                raise RuntimeError("begin was not confirmed as this audio import")
            token, name = reply["token"], reply["name"]
            offset, sent_crc = 0, 0
            while offset < total:
                chunk = source.read(min(480, total - offset))
                if len(chunk) != min(480, total - offset):
                    raise RuntimeError("audio file changed during import")
                sent_crc = zlib.crc32(chunk, sent_crc)
                payload = struct.pack("<4sIII", b"AUI1", 2, token, offset) + chunk
                write_once(payload, "writing", offset + len(chunk), offset)
                offset += len(chunk)
            if (sent_crc & 0xFFFFFFFF) != crc or os.fstat(source.fileno()).st_size != total:
                raise RuntimeError("audio file changed during import")
            reply = write_once(control(3, token), "complete", total, total)
            return {**reply, "device_id": device, "bytes": total, "crc32": crc}
        except (Exception, KeyboardInterrupt):
            if token:
                # Do not abort a foreign, expired, or already published transaction.
                until = time.monotonic() + 5
                try:
                    current, _, _ = exchange(control(4, token), token, until)
                    if current["ok"] and current.get("state") == "writing" and matches(current, token, name):
                        exchange(control(5, token), token, until)
                except (OSError, RuntimeError, ValueError, http.client.HTTPException):
                    pass  # The device expires an abandoned transaction after 30 seconds.
            raise


# app_input_t as the RISC-V compiler lays it out: kind, dev, then a 4-aligned union.
INPUT_SIZE = 20
PI_KEY, PI_MOUSE, PI_PAD = 1, 2, 3


def inject(device, endpoint, body):
    rpc_raw(device, endpoint, 2, body.ljust(INPUT_SIZE, b"\0").hex())


def key_event(dev, usage, down, cp=0, mods=0):
    return struct.pack("<BBxxBB?xI", PI_KEY, dev, usage, mods, down, cp)


def mouse_event(dev, dx, dy, buttons, wheel=0):
    return struct.pack("<BBxxhhbbB", PI_MOUSE, dev, dx, dy, wheel, 0, buttons)


def pad_event(dev, buttons):
    return struct.pack("<BBxxIbbbbBBBxI", PI_PAD, dev, buttons, 0, 0, 0, 0, 0, 0, 12, 0)


def text_usage(ch):
    """US layout: (usage, codepoint) for a character, None if it has no key here."""
    if "a" <= ch <= "z":
        return 0x04 + ord(ch) - ord("a"), ord(ch)
    if "1" <= ch <= "9":
        return 0x1E + ord(ch) - ord("1"), ord(ch)
    special = {"0": 0x27, " ": 0x2C, "\n": 0x28, ".": 0x37, ",": 0x36, "-": 0x2D}
    if ch in special:
        return special[ch], 0 if ch == "\n" else ord(ch)
    return None


def pick(names, i):
    return names[i] if 0 <= i < len(names) else str(i)


def describe(s):
    pct, charging, ma = s["bat"]
    parts = [f"bus={s['bus']}", f"battery={pct}% {ma:+d}mA" + (" charging" if charging else "")]
    if s["oc"]:
        parts.append("OVERCURRENT")
    state, w, h, fps, stream, streams = s["cam"]
    if state:
        parts.append(f"camera={pick(CAM, state)} {w}x{h}@{fps} stream {stream}/{streams}")
    mic, spk, level, src, sink, rec, play, mon, hz10 = s["aud"]
    if mic or spk:
        parts.append(f"usb-audio mic={mic} spk={spk} level={level}")
    if rec or play or mon:
        parts.append(f"rec={rec} play={play} monitor={mon} src={src} sink={sink}")
    if hz10:
        parts.append(f"pitch={hz10 / 10:.1f}Hz")
    if s["drv"][0]:
        parts.append(f"drive={pick(DRIVE, s['drv'][0])} {s['drv'][2]}/{s['drv'][1]}MB free")
    if "lib" in s:
        ok, total, free, photos, recs, notes, lapses = s["lib"]
        parts.append(f"nand={'ok' if ok else 'MISSING'} {free // 1024}/{total // 1024}MB free "
                     f"photos={photos} rec={recs} notes={notes} lapse={lapses}")
    for addr, vidpid, kind, speed, status, reason, port, ma_req, caps, name in s["dev"]:
        why = pick(REASONS, reason)
        parts.append(f"\n  dev{addr} {vidpid} {pick(KINDS, kind)} {pick(SPEEDS, speed)}-speed "
                     f"{pick(STATUS, status)}{'(' + why + ')' if why else ''} port={port} {ma_req}mA "
                     f"caps=0x{caps:x} '{name}'")
    if s["more"]:
        parts.append(f"\n  (+{s['more']} more)")
    return " ".join(parts)


def main():
    ap = argparse.ArgumentParser(epilog="Import: %(prog)s DEVICE_ID ENDPOINT --import-audio FILE --gateway URL")
    ap.add_argument("device")
    ap.add_argument("endpoint")
    ap.add_argument("--watch", type=float)
    ap.add_argument("--heap", action="store_true")
    ap.add_argument("--tasks", action="store_true")
    ap.add_argument("--tap", nargs=2, type=int, metavar=("X", "Y"))
    ap.add_argument("--swipe", nargs=4, type=int, metavar=("X0", "Y0", "X1", "Y1"))
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--test", metavar="CMD")
    ap.add_argument("--import-audio", metavar="FILE", help="import WAV, Ogg Opus or MP3 as a new NAND recording")
    ap.add_argument("--gateway", metavar="URL", help="existing Gateway HTTP URL for --import-audio (ENDPOINT is unused)")
    ap.add_argument("--dev", type=int, default=1, help="USB address the injected events come from")
    ap.add_argument("--type", metavar="TEXT")
    ap.add_argument("--key", type=lambda v: int(v, 0), metavar="USAGE")
    ap.add_argument("--mouse", nargs=3, type=lambda v: int(v, 0), metavar=("DX", "DY", "BTN"))
    ap.add_argument("--pad", type=lambda v: int(v, 0), metavar="BTN")
    a = ap.parse_args()
    if a.import_audio:
        try:
            result = import_audio(a.device, a.import_audio, a.gateway)
        except (Exception, KeyboardInterrupt) as err:
            print(json.dumps({"ok": False, "device_id": a.device, "error": str(err) or "interrupted"}))
            return 1
        print(json.dumps(result))
        return 0
    if a.test:
        print(json.dumps(test(a.device, a.endpoint, a.test)))
        return
    if a.type is not None:
        for ch in a.type.replace("\\n", "\n"):
            k = text_usage(ch)
            if not k:
                raise SystemExit(f"no key for {ch!r}")
            inject(a.device, a.endpoint, key_event(a.dev, k[0], True, k[1]))
            inject(a.device, a.endpoint, key_event(a.dev, k[0], False))
        return
    if a.key is not None:
        inject(a.device, a.endpoint, key_event(a.dev, a.key, True))
        inject(a.device, a.endpoint, key_event(a.dev, a.key, False))
        return
    if a.mouse:
        inject(a.device, a.endpoint, mouse_event(a.dev, *a.mouse))
        return
    if a.pad is not None:
        inject(a.device, a.endpoint, pad_event(a.dev, a.pad))
        inject(a.device, a.endpoint, pad_event(a.dev, 0))
        return
    if a.heap:
        print(json.dumps(rpc(a.device, a.endpoint, 3)))
        return
    if a.tasks:
        t = rpc(a.device, a.endpoint, 5)
        print(f"audio loops={t['audio'][0]} step={t['audio'][1]}")
        for name, state, free in t["tasks"]:
            print(f"  {name:11} {pick(TASK_STATES, state) if state >= 0 else 'absent':9} stack free {free}")
        return
    if a.tap:
        pointer(a.device, a.endpoint, 0, *a.tap)
        pointer(a.device, a.endpoint, 2, *a.tap)
        return
    if a.swipe:
        x0, y0, x1, y1 = a.swipe
        pointer(a.device, a.endpoint, 0, x0, y0)
        for i in range(1, 5):
            pointer(a.device, a.endpoint, 1, x0 + (x1 - x0) * i // 4, y0 + (y1 - y0) * i // 4)
        pointer(a.device, a.endpoint, 2, x1, y1)
        return
    last = None
    while True:
        try:
            s = rpc(a.device, a.endpoint, 4)
            line = json.dumps(s) if a.json else describe(s)
        except (RuntimeError, ValueError, subprocess.TimeoutExpired) as err:
            line = f"unreachable: {err}"
        if line != last:
            print(time.strftime("%H:%M:%S"), line, flush=True)
            last = line
        if not a.watch:
            return
        time.sleep(a.watch)


if __name__ == "__main__":
    sys.exit(main())
