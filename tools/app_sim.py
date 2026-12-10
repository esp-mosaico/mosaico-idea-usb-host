#!/usr/bin/env python3
"""USB Host host simulator: the device UI core (build-host/libapp_preview) driven
from Python. The framebuffer is exactly what the board's GSP canvas shows.

  app_sim.py frames [--out design/out] [--lang zh|en|both] [--only name,name]
      Render all or selected design states (design/frames.json) to PNG.
  app_sim.py walk [--lang zh|en|both]
      Open every page with every device setup, tap every hit target, press
      back, and report crashes, text overflow and pages without a way back.
  app_sim.py audio [--lang zh|en|both]
      Check immediate audio-page exits and subfolder playback toggles.
  app_sim.py serve [--port 8791]
      Browser preview at http://127.0.0.1:8791/ with device plug buttons.

Build the library first: tools/build_host.sh. Needs Pillow and numpy.
"""
import argparse
import ctypes
import io
import json
import pathlib
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

import numpy as np
from PIL import Image, ImageDraw

ROOT = pathlib.Path(__file__).resolve().parent.parent
LIB = ROOT / "build-host" / ("libapp_preview.dylib" if sys.platform == "darwin" else "libapp_preview.so")
FRAMES = ROOT / "design" / "frames.json"
KINDS = ["none", "keyboard", "mouse", "gamepad", "camera", "audio", "drive", "midi", "hub", "other"]


def panel_mask():
    m = Image.new("L", (1920, 1920), 0)
    ImageDraw.Draw(m).rounded_rectangle((0, 0, 1919, 1919), radius=240, fill=255)
    return m.resize((480, 480), Image.LANCZOS)


class AppSim:
    def __init__(self, lang="zh"):
        self.lib = ctypes.CDLL(str(LIB))
        L = self.lib
        L.pv_create.argtypes = [ctypes.c_int]
        L.pv_tick.argtypes = [ctypes.c_uint32]
        L.pv_pointer.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_uint32]
        L.pv_key_ai.argtypes = [ctypes.c_uint32]
        L.pv_key.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint32]
        L.pv_mouse.argtypes = [ctypes.c_int] * 4 + [ctypes.c_uint32]
        L.pv_pad.argtypes = [ctypes.c_uint] + [ctypes.c_int] * 6 + [ctypes.c_uint32]
        L.pv_midi.argtypes = [ctypes.c_int] * 3 + [ctypes.c_uint32]
        L.pv_media.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_uint32]
        L.pv_fb.restype = ctypes.POINTER(ctypes.c_uint16)
        L.pv_scenario.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
        L.pv_page.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
        L.pv_set.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32]
        L.pv_state.argtypes = [ctypes.c_char_p, ctypes.c_int]
        L.pv_actions.argtypes = [ctypes.c_char_p, ctypes.c_int]
        L.pv_stale.argtypes = [ctypes.POINTER(ctypes.c_int)]
        self.t = 1000
        self.lock = threading.RLock()
        self.mask = panel_mask()
        self.create(lang)

    # time is simulated so renders are repeatable
    def advance(self, ms=16):
        with self.lock:
            end = self.t + ms
            while self.t < end:
                self.t += 16
                self.lib.pv_tick(self.t)
                self.lib.pv_render()

    def create(self, lang):
        with self.lock:
            self.lang = lang
            self.lib.pv_create(1 if lang == "zh" else 0)
            self.advance(32)

    def scenario(self, name):
        with self.lock:
            self.lib.pv_scenario(name.encode(), self.t)
            self.advance(32)

    def page(self, name):
        with self.lock:
            r = self.lib.pv_page(name.encode(), self.t)
            self.advance(32)
            return r == 0

    def set(self, key, value):
        with self.lock:
            r = self.lib.pv_set(key.encode(), str(value).encode(), self.t)
            self.advance(32)
            return r == 0

    def tap(self, x, y, hold=60):
        with self.lock:
            self.lib.pv_pointer(int(x), int(y), 1, self.t)
            self.advance(hold)
            self.lib.pv_pointer(int(x), int(y), 0, self.t)
            self.advance(48)

    def tap_act(self, name):
        """Taps the hit target of an action: "back", "row4", "btn1", "key65"."""
        acts = self.actions()
        base = name.rstrip("0123456789")
        off = int(name[len(base):] or 0)
        act = acts.get(name, acts[base + "0"] + off if base + "0" in acts else None)
        for a, x, y, w, h, *_ in self.state()["hits"]:
            if a == act:
                self.tap(x + w // 2, y + h // 2)
                return
        raise SystemExit(f"no hit for {name} on {self.state()['page']}")

    def drag(self, x0, y0, x1, y1, ms=240):
        with self.lock:
            steps = max(2, ms // 16)
            self.lib.pv_pointer(x0, y0, 1, self.t)
            for i in range(1, steps + 1):
                self.advance(16)
                self.lib.pv_pointer(x0 + (x1 - x0) * i // steps, y0 + (y1 - y0) * i // steps, 1, self.t)
            self.lib.pv_pointer(x1, y1, 0, self.t)
            self.advance(48)

    def stale(self):
        """Pixels the partial redraws left different from a full redraw, and their bounds."""
        with self.lock:
            box = (ctypes.c_int * 4)()
            return self.lib.pv_stale(box), list(box)

    def key_ai(self):
        with self.lock:
            self.lib.pv_key_ai(self.t)
            self.advance(48)

    def key(self, usage, mods=0, cp=0):
        with self.lock:
            self.lib.pv_key(usage, mods, 1, cp, self.t)
            self.advance(16)
            self.lib.pv_key(usage, mods, 0, 0, self.t)
            self.advance(16)

    def type(self, text):
        for ch in text:
            o = ord(ch)
            if "a" <= ch <= "z":
                self.key(0x04 + o - 97, 0, o)
            elif "A" <= ch <= "Z":
                self.key(0x04 + o - 65, 2, o)
            elif "1" <= ch <= "9":
                self.key(0x1E + o - 49, 0, o)
            elif ch == "0":
                self.key(0x27, 0, o)
            elif ch == " ":
                self.key(0x2C, 0, o)
            elif ch == "\n":
                self.key(0x28, 0, 0)
            else:
                self.key(0x2D, 0, o)

    def state(self):
        buf = ctypes.create_string_buffer(1 << 16)
        with self.lock:
            self.lib.pv_state(buf, len(buf))
        return json.loads(buf.value.decode())

    def actions(self):
        buf = ctypes.create_string_buffer(4096)
        self.lib.pv_actions(buf, len(buf))
        return json.loads(buf.value.decode())

    def image(self, raw=False):
        with self.lock:
            a = np.ctypeslib.as_array(self.lib.pv_fb(), shape=(480 * 480,)).copy()
        r = ((a >> 11) & 0x1F).astype(np.uint8)
        g = ((a >> 5) & 0x3F).astype(np.uint8)
        b = (a & 0x1F).astype(np.uint8)
        rgb = np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], axis=-1).reshape(480, 480, 3)
        im = Image.fromarray(rgb, "RGB")
        if not raw:
            bg = Image.new("RGB", im.size, (0, 0, 0))
            bg.paste(im, (0, 0), self.mask)
            im = bg
        return im


# ---- frames ------------------------------------------------------------------------------
def run_steps(p, steps):
    for s in steps:
        op, *args = s
        if op == "scenario":
            p.scenario(args[0])
        elif op == "page":
            if not p.page(args[0]):
                raise SystemExit(f"unknown page {args[0]}")
        elif op == "set":
            p.set(args[0], args[1])
        elif op == "tap":
            p.tap(args[0], args[1])
        elif op == "act":
            p.tap_act(args[0])
        elif op == "drag":
            p.drag(*args)
        elif op == "type":
            p.type(args[0])
        elif op == "key":
            p.key(*args)
        elif op in ("keydown", "keyup"):
            p.lib.pv_key(args[0], 0, 1 if op == "keydown" else 0, 0, p.t)
            p.advance(16)
        elif op == "mouse":
            p.lib.pv_mouse(args[0], args[1], args[2] if len(args) > 2 else 0, args[3] if len(args) > 3 else 0, p.t)
            p.advance(16)
        elif op == "pad":
            p.lib.pv_pad(args[0], *(list(args[1:]) + [0] * 6)[:6], p.t)
            p.advance(16)
        elif op == "midi":
            p.lib.pv_midi(args[0], args[1], args[2], p.t)
            p.advance(16)
        elif op == "wait":
            p.advance(args[0])
        elif op == "ai":
            p.key_ai()
        else:
            raise SystemExit(f"unknown step {op}")


def cmd_frames(args):
    frames = json.loads(FRAMES.read_text())
    if args.only:
        names = {name.strip() for name in args.only.split(",")}
        unknown = names - {f["name"] for f in frames}
        if unknown:
            raise SystemExit("unknown frame name(s) in --only: " + ", ".join(repr(name) for name in sorted(unknown)))
        frames = [f for f in frames if f["name"] in names]
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    langs = ["zh", "en"] if args.lang == "both" else [args.lang]
    over = 0
    for lang in langs:
        for f in frames:
            p = AppSim(lang)
            run_steps(p, f["steps"])
            p.advance(f.get("settle", 80))
            st = p.state()
            name = f"{f['name']}{'' if lang == 'zh' else '.en'}.png"
            p.image().save(out / name)
            for o in st["overflow"]:
                over += 1
                print(f"  overflow {name}: {o}")
    print(f"{len(frames) * len(langs)} frames -> {out}, {over} overflow")
    return 1 if over and args.strict else 0


# ---- walk --------------------------------------------------------------------------------
SETUPS = ["empty", "keyboard", "mouse", "gamepad", "camera", "audio", "drive", "midi", "hub", "desk", "other"]


# Device input per page, each step followed by a check that partial redraws
# match a full one: (setup, page, [step, ...]) in run_steps form.
INPUTS = [
    ("keyboard", "piano", [("keydown", 0x04), ("wait", 48), ("keyup", 0x04), ("wait", 48), ("keydown", 0x16)]),
    ("keyboard", "typewriter", [("type", "hello\nplug"), ("key", 0x2A), ("key", 0x50), ("key", 0x52)]),
    ("keyboard", "device", [("key", 0x04), ("key", 0x05), ("key", 0x28)]),
    ("mouse", "paint", [("mouse", 40, 30, 0, 0), ("mouse", 20, 10, 0, 1), ("mouse", 0, 0, 2, 0),
                        ("mouse", 0, 0, -1, 0), ("act", "btn6"), ("act", "btn2"), ("wait", 4500)]),
    ("gamepad", "game", [("pad", 1), ("pad", 0), ("pad", 0x10000), ("wait", 600), ("pad", 0), ("wait", 900)]),
    ("gamepad", "padtest", [("pad", 1 | 0x2000 | 0x20), ("pad", 0, 100, -100), ("pad", 0)]),
    ("midi", "synth", [("midi", 0x90, 60, 100), ("midi", 0x90, 64, 90), ("midi", 0x80, 60, 0)]),
    ("audio", "recorder", [("act", "btn0"), ("wait", 1200), ("act", "btn0")]),
    ("audio", "tuner", [("wait", 1500)]),
    ("audio", "monitor", [("act", "btn0"), ("wait", 600), ("act", "btn0")]),
    ("camera", "camera", [("wait", 900), ("act", "btn0"), ("wait", 600)]),
]


def cmd_walk(args):
    langs = ["zh", "en"] if args.lang == "both" else [args.lang]
    problems = []
    pages_seen = set()
    taps = 0

    def stale(p, where):
        n, box = p.stale()
        if n:
            problems.append(f"{where}: {n} stale pixels in {box} (partial redraw missed them)")

    for lang in langs:
        p = AppSim(lang)
        for setup, page, steps in INPUTS:
            p.create(lang)
            p.scenario(setup)
            p.page("home")
            if not p.page(page):
                problems.append(f"[{lang}/{setup}] no page {page}")
                continue
            for s in steps:
                run_steps(p, [s])
                stale(p, f"[{lang}/{setup}] {page} after {s}")
        for setup in SETUPS:
            p.create(lang)
            p.scenario(setup)
            # every page reachable from a page name
            for page in PAGES:
                p.page("home")
                if not p.page(page):
                    continue
                st = p.state()
                pages_seen.add(st["page"])
                for o in st["overflow"]:
                    problems.append(f"[{lang}/{setup}] overflow on {page}: {o}")
                stale(p, f"[{lang}/{setup}] {page} opened")
                p.advance(5000)  # hints and toasts that time out
                stale(p, f"[{lang}/{setup}] {page} after 5 s")
                hits = [h for h in st["hits"]]
                for act, x, y, w, h, *_ in hits[: args.max_hits]:
                    p.page("home")
                    p.page(page)
                    p.tap(x + w // 2, y + h // 2)
                    taps += 1
                    stale(p, f"[{lang}/{setup}] {page} act {act}")
                    st2 = p.state()
                    for o in st2["overflow"]:
                        problems.append(f"[{lang}/{setup}] overflow after {page} act {act}: {o}")
                    pages_seen.add(st2["page"])
                    if st2["page"] != "home":
                        for _ in range(6):
                            p.key_ai()
                            if p.state()["page"] == "home" and p.state()["sheet"] == 0:
                                break
                        st3 = p.state()
                        if st3["page"] != "home" or st3["sheet"] != 0:
                            problems.append(f"[{lang}/{setup}] stuck on {st3['page']} after {page} act {act}")
    for q in problems[:80]:
        print(q)
    print(f"walk: {taps} taps, {len(pages_seen)} pages seen, {len(problems)} problems")
    missing = sorted(set(PAGES) - pages_seen)
    if missing:
        print("pages never reached:", ", ".join(missing))
    return 1 if problems else 0


PAGES = ["home", "kind", "inspect", "device", "typewriter", "notes", "piano", "paint", "game", "padtest", "camera",
         "mirror", "lapse", "gallery", "photo", "recorder", "monitor", "tuner", "playback", "files", "copy", "synth",
         "settings", "language", "wifi", "about"]


def cmd_audio(args):
    problems = []
    checks = 0

    def check(ok, where):
        nonlocal checks
        checks += 1
        if not ok:
            problems.append(where)

    def tap_now(p, name):
        # Deliver real pointer events without polling a newer backend snapshot.
        acts = p.actions()
        base = name.rstrip("0123456789")
        off = int(name[len(base):] or 0)
        act = acts.get(name, acts[base + "0"] + off if base + "0" in acts else None)
        for a, x, y, w, h, *_ in p.state()["hits"]:
            if a == act:
                p.lib.pv_pointer(x + w // 2, y + h // 2, 1, p.t)
                p.t += 1
                p.lib.pv_pointer(x + w // 2, y + h // 2, 0, p.t)
                p.t += 1
                return
        raise AssertionError(f"no hit for {name} on {p.state()['page']}")

    langs = ["zh", "en"] if args.lang == "both" else [args.lang]
    for lang in langs:
        for page, action, field in [("recorder", "btn0", "recording"), ("monitor", "btn0", "monitoring"),
                                    ("playback", "row0", "playing"), ("files", "row1", "playing"),
                                    ("tuner", None, "tuning")]:
            for exit_to in ("back", "home"):
                for settled in (False, True):
                    p = AppSim(lang)
                    p.scenario("desk")
                    if page == "files":
                        p.set("plug", "drive")
                    p.page("home")
                    p.lib.pv_page(page.encode(), p.t)
                    p.lib.pv_render()
                    if page == "files":
                        p.tap_act("row1")  # Open Music before the measured start.
                    if action:
                        tap_now(p, action)
                    where = f"[{lang}/{page}/{exit_to}/{'polled' if settled else 'same-tick'}]"
                    if settled:
                        p.advance(16)
                        check(p.state()["audio"][field], where + " instrument missed active audio")
                    if exit_to == "back":
                        tap_now(p, "back")
                    else:
                        p.lib.pv_key(0x4A, 8, 1, 0, p.t)  # GUI + Home.
                    p.advance(16)
                    state = p.state()
                    check(state["page"] == "home", where + " did not reach home")
                    check(not state["audio"][field], where + " audio remained active after exit")
                    check(p.stale()[0] == 0, where + " partial redraw differs from full frame")

        p = AppSim(lang)
        p.scenario("drive")
        p.page("home")
        p.page("files")
        p.tap_act("row1")  # Music directory; row0 is now its parent.
        _, x, y, w, h, *_ = next(hit for hit in p.state()["hits"] if hit[0] == p.actions()["row0"] + 1)
        idle = np.array(p.image(raw=True))
        p.tap_act("row1")
        check(p.state()["audio"]["playing"], f"[{lang}/subfolder] audio did not start")
        check(np.count_nonzero(np.array(p.image(raw=True))[y:y + h, x:x + w] != idle[y:y + h, x:x + w]) > 0,
              f"[{lang}/subfolder] playing row did not change")
        p.tap_act("row1")
        check(not p.state()["audio"]["playing"], f"[{lang}/subfolder] same row did not stop playback")
        check(p.stale()[0] == 0, f"[{lang}/subfolder] partial redraw differs from full frame")

    for problem in problems:
        print(problem)
    print(f"audio: {checks} checks, {len(problems)} problems")
    return 1 if problems else 0


# ---- serve -------------------------------------------------------------------------------
PAGE_HTML = """<!doctype html><meta charset=utf-8><title>USB Host preview</title>
<style>body{background:#111;color:#ccc;font:14px system-ui;display:flex;gap:24px;padding:24px}
img{width:480px;height:480px;border-radius:60px;cursor:crosshair}button{margin:2px;background:#222;color:#ddd;
border:1px solid #444;border-radius:6px;padding:6px 10px}</style>
<img id=s src=/screenshot.png><div><div id=k></div><p><button onclick="ai()">AI / back</button>
<button onclick="lang('zh')">中文</button><button onclick="lang('en')">EN</button></p><pre id=st></pre></div>
<script>
const K=%s;let down=false;const s=document.getElementById('s');
K.slice(1).forEach(k=>{for(const [v,l] of [['plug','+ '],['unplug','− ']]){const b=document.createElement('button');
b.textContent=l+k;b.onclick=()=>fetch('/set?'+v+'='+k).then(r);document.getElementById('k').appendChild(b)}});
function r(){s.src='/screenshot.png?'+Date.now();fetch('/state').then(x=>x.json()).then(j=>{delete j.hits;
document.getElementById('st').textContent=JSON.stringify(j,null,1)})}
function pt(e,k){const b=s.getBoundingClientRect();fetch(`/input?x=${Math.round(e.clientX-b.left)}&y=${Math.round(e.clientY-b.top)}&k=${k}`)}
s.onmousedown=e=>{down=true;pt(e,'down');e.preventDefault()};s.onmousemove=e=>{if(down)pt(e,'move')};
s.onmouseup=e=>{down=false;pt(e,'up');setTimeout(r,120)};
function ai(){fetch('/key?k=ai').then(r)}function lang(l){fetch('/lang?l='+l).then(r)}setInterval(r,500);
</script>"""


def cmd_serve(args):
    p = AppSim(args.lang)

    def pump():
        while True:
            p.advance(16)
            time.sleep(0.016)

    threading.Thread(target=pump, daemon=True).start()

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def send(self, body, ctype="application/json"):
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            u = urlparse(self.path)
            q = {k: v[0] for k, v in parse_qs(u.query).items()}
            if u.path == "/":
                return self.send((PAGE_HTML % json.dumps(KINDS)).encode(), "text/html; charset=utf-8")
            if u.path == "/screenshot.png":
                b = io.BytesIO()
                p.image(raw="raw" in q).save(b, "PNG")
                return self.send(b.getvalue(), "image/png")
            if u.path == "/input":
                with p.lock:
                    p.lib.pv_pointer(int(q["x"]), int(q["y"]), 0 if q.get("k") == "up" else 1, p.t)
            elif u.path == "/tap":
                p.tap(int(q["x"]), int(q["y"]), int(q.get("hold", 60)))
            elif u.path == "/key":
                p.key_ai()
            elif u.path == "/scenario":
                p.scenario(q["name"])
            elif u.path == "/set":
                for k, v in q.items():
                    p.set(k, v)
            elif u.path == "/lang":
                p.create(q.get("l", "zh"))
            return self.send(json.dumps(p.state()).encode())

    print(f"http://127.0.0.1:{args.port}/")
    ThreadingHTTPServer(("127.0.0.1", args.port), H).serve_forever()


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    f = sub.add_parser("frames")
    f.add_argument("--out", default=str(ROOT / "design" / "out"))
    f.add_argument("--lang", default="zh")
    f.add_argument("--only", default="")
    f.add_argument("--strict", action="store_true")
    w = sub.add_parser("walk")
    w.add_argument("--lang", default="both")
    w.add_argument("--max-hits", type=int, default=40)
    a = sub.add_parser("audio")
    a.add_argument("--lang", default="zh", choices=["zh", "en", "both"])
    s = sub.add_parser("serve")
    s.add_argument("--port", type=int, default=8791)
    s.add_argument("--lang", default="zh")
    a = ap.parse_args()
    if not LIB.exists():
        raise SystemExit("build the library first: tools/build_host.sh")
    sys.exit({"frames": cmd_frames, "walk": cmd_walk, "audio": cmd_audio, "serve": cmd_serve}[a.cmd](a))


if __name__ == "__main__":
    main()
