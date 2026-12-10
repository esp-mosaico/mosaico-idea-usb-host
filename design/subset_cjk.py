#!/usr/bin/env python3
"""Subset Noto Sans CJK SC (Regular + Medium) to the characters USB Host draws.

Needs fontTools. Source: ~/Library/Fonts/NotoSansCJK.ttc (face 27 = SC Regular,
17 = SC Medium). Output goes to ui/fonts/NotoSansSC-Plug{Regular,Medium}.otf
under the SIL Open Font License 1.1. Run it before tools/gen_ui.py whenever a
string or a C literal gains a new character.
"""
import pathlib
import sys

from fontTools import subset
from fontTools.ttLib import TTFont

ROOT = pathlib.Path(__file__).resolve().parent.parent
TTC = pathlib.Path.home() / "Library" / "Fonts" / "NotoSansCJK.ttc"
FACES = {"Regular": 27, "Medium": 17}
PUNCT = "，。：；！？、（）《》“”·…"


def sources():
    yield ROOT / "design" / "strings.json"
    folders = [ROOT / "components" / "app_ui" / "src", ROOT / "main", *sorted((ROOT / "components").glob("app_*"))]
    for folder in folders:
        if folder.is_dir():
            yield from sorted(folder.glob("*.[ch]"))


def wanted_chars() -> str:
    text = "".join(p.read_text(encoding="utf-8") for p in sources() if p.exists())
    return "".join(sorted({c for c in text if ord(c) >= 0x2E80 or c in PUNCT}))


def main() -> int:
    chars = wanted_chars()
    out_dir = ROOT / "ui" / "fonts"
    for style, index in FACES.items():
        font = TTFont(TTC, fontNumber=index)
        opts = subset.Options()
        opts.layout_features = ["*"]
        opts.name_IDs = ["*"]
        opts.notdef_outline = True
        sub = subset.Subsetter(opts)
        sub.populate(text=chars)
        sub.subset(font)
        dst = out_dir / f"NotoSansSC-Plug{style}.otf"
        font.save(dst)
        print(f"{dst.name}: {len(chars)} chars, {dst.stat().st_size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
