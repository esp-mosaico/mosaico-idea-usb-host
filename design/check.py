#!/usr/bin/env python3
"""Screen-contract checks for the USB Host design frames, rendered by the device UI
core itself (tools/app_sim.py, build-host/libapp_preview).

Writes design/out/<frame>[.en].png, design/out/check.json and
design/out/contact[.en].png (panel corners painted black).

Rules (ESP-Mosaico 480x480 CO5300, 60 px round corners), as in usb-port:
  * visible content stays 8 px from straight edges and 4 px inside the corner
    arcs (safe radius 56 around the panel-corner centres), except frames
    marked "full_bleed" (live camera, photo), whose hit areas must be safe;
  * hit areas >= 59 px on the short side, header actions >= 44 px, keyboard
    keys >= 42 px;
  * >= 12 px between neighbouring actions, >= 8 px between a header action and
    stage content, >= 4 px between keys;
  * every font in the generated table is >= 20 px, and no text overflows.
Surfaces (canvas, live view) and the modal scrim hold other hits by design and
are left out of the spacing checks; a row cut by the edge of a scrolling list
is scroll content and is not held to the size rule.

  python3 design/check.py [--lang zh|en|both] [--only a,b]
"""
import argparse
import json
import math
import pathlib
import re
import sys

from PIL import Image

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
OUT = HERE / "out"
sys.path.insert(0, str(ROOT / "tools"))
from app_sim import FRAMES, AppSim, run_steps  # noqa: E402

EDGE, CORNER_R, SAFE_R, INK_MIN = 8, 60, 56, 16
HIT_MIN, HEADER_HIT_MIN, KEY_HIT_MIN = 59, 44, 42
GAP_MIN, HEADER_GAP_MIN, KEY_GAP_MIN, TEXT_MIN = 12, 8, 4, 20
K_HEADER, K_BUTTON, K_PRIMARY, K_ROW, K_SURFACE, K_KEY, K_SCRIM = range(7)
KIND_NAME = ["header", "button", "primary", "row", "surface", "key", "scrim"]


def safe(x, y):
    if x < EDGE or y < EDGE or x > 480 - EDGE or y > 480 - EDGE:
        return False
    cx = CORNER_R if x < CORNER_R else 480 - CORNER_R if x > 480 - CORNER_R else None
    cy = CORNER_R if y < CORNER_R else 480 - CORNER_R if y > 480 - CORNER_R else None
    return cx is None or cy is None or math.hypot(x - cx, y - cy) <= SAFE_R


def gap(a, b):
    dx = max(b[0] - (a[0] + a[2]), a[0] - (b[0] + b[2]), 0)
    dy = max(b[1] - (a[1] + a[3]), a[1] - (b[1] + b[3]), 0)
    return dx == 0 and dy == 0, math.hypot(dx, dy) if dx and dy else max(dx, dy)


def contains(a, b):
    return a[0] <= b[0] and a[1] <= b[1] and a[0] + a[2] >= b[0] + b[2] and a[1] + a[3] >= b[1] + b[3]


def font_sizes():
    gen = ROOT / "components" / "app_ui" / "generated"
    text = "".join(p.read_text(errors="ignore") for p in gen.glob("*.h"))
    return sorted({int(m) for m in re.findall(r"\bPF_[A-Z]+(\d+)\b", text)})


def check(frame, st, img, names):
    issues = []
    if frame.get("full_bleed"):
        for act, x, y, w, h, kind, r in st["hits"]:
            if kind in (K_SURFACE, K_SCRIM):
                continue
            # the outermost point of each rounded corner
            k = min(r, w / 2, h / 2) * (1 - 1 / math.sqrt(2))
            for cx, cy in ((x + k, y + k), (x + w - k, y + k), (x + k, y + h - k), (x + w - k, y + h - k)):
                if not safe(cx, cy):
                    issues.append(f"{names(act)} corner ({cx:.0f},{cy:.0f}) outside safe area")
                    break
    else:
        px = img.load()
        bad = [(x, y) for y in range(480) for x in range(480)
               if max(px[x, y]) > INK_MIN and not safe(x + 0.5, y + 0.5)]
        if bad:
            xs, ys = [p[0] for p in bad], [p[1] for p in bad]
            issues.append(f"{len(bad)} px outside safe area, bbox x{min(xs)}-{max(xs)} y{min(ys)}-{max(ys)}")
    # under a sheet or confirm only the modal's own hits are live
    hits = st["hits"]
    scrim = next((i for i, h in enumerate(hits) if h[5] == K_SCRIM), -1)
    live = [h for h in hits[scrim + 1:] if h[5] not in (K_SURFACE, K_SCRIM)]
    top, view_h, content = st["list"]
    for act, x, y, w, h, kind, _ in live:
        need = HEADER_HIT_MIN if kind == K_HEADER else KEY_HIT_MIN if kind == K_KEY else HIT_MIN
        cut = kind == K_ROW and content > view_h and (y == top or y + h == top + view_h)
        if min(w, h) < need and not cut:
            issues.append(f"{names(act)} ({KIND_NAME[kind]}) hit {w}x{h} < {need}")
    for i, a in enumerate(live):
        for b in live[i + 1:]:
            ra, rb = a[1:5], b[1:5]
            if contains(ra, rb) or contains(rb, ra):
                continue
            overlap, g = gap(ra, rb)
            if a[5] == K_KEY and b[5] == K_KEY:
                need = KEY_GAP_MIN
            elif (a[5] == K_HEADER) != (b[5] == K_HEADER):
                need = HEADER_GAP_MIN
            else:
                need = GAP_MIN
            if overlap:
                issues.append(f"{names(a[0])} overlaps {names(b[0])}")
            elif g < need - 0.01:
                issues.append(f"{names(a[0])} / {names(b[0])} gap {g:.1f} < {need}")
    issues += [f"overflow: {o}" for o in st["overflow"]]
    return issues


def contact(paths, dest):
    cols = 5
    rows = math.ceil(len(paths) / cols)
    sheet = Image.new("RGB", (cols * 500 + 20, rows * 500 + 20), (24, 24, 26))
    for i, p in enumerate(paths):
        sheet.paste(Image.open(p), (20 + (i % cols) * 500, 20 + (i // cols) * 500))
    sheet.save(dest)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lang", default="both")
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    OUT.mkdir(exist_ok=True)
    frames = json.loads(FRAMES.read_text())
    if args.only:
        frames = [f for f in frames if f["name"] in args.only.split(",")]
    langs = ["zh", "en"] if args.lang == "both" else [args.lang]
    sizes = font_sizes()
    result, failed = [], 0
    if not sizes or sizes[0] < TEXT_MIN:
        print(f"FAIL fonts: smallest generated font {sizes[:1]} < {TEXT_MIN} px")
        failed += 1
    for lang in langs:
        paths = []
        for f in frames:
            p = AppSim(lang)
            run_steps(p, f["steps"])
            p.advance(f.get("settle", 80))
            st = p.state()
            acts = {v: k for k, v in p.actions().items()}

            def names(act):
                if act in acts:
                    return acts[act]
                base = max((v for v in acts if v <= act), default=None)
                return f"{acts[base].rstrip('0123456789')}{act - base}" if base is not None else str(act)

            name = f"{f['name']}{'' if lang == 'zh' else '.en'}"
            path = OUT / f"{name}.png"
            p.image().save(path)
            paths.append(path)
            issues = check(f, st, p.image(raw=True), names)
            failed += bool(issues)
            result.append({"name": name, "page": st["page"], "issues": issues})
            print(f"{'FAIL' if issues else 'ok  '} {name}")
            for i in issues:
                print(f"     - {i}")
        contact(paths, OUT / f"contact{'' if lang == 'zh' else '.en'}.png")
    (OUT / "check.json").write_text(json.dumps(result, indent=1, ensure_ascii=False))
    print(f"{len(result) - failed}/{len(result)} frames pass, fonts {sizes[0] if sizes else '?'}..{sizes[-1] if sizes else '?'} px")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
