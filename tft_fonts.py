"""TFT_eSPI's built-in fonts 2, 4 and 7, decoded from the library's C sources, for pixel-accurate
previews of the device screen on the Mac (see claude_preview.py).

Font 2 is a plain bitmap: each row is (width + 6) // 8 bytes, most significant bit first.
Fonts 4 and 7 are run-length encoded over width x height pixels, row by row: a byte with the
top bit set is a run of (b & 0x7F) + 1 lit pixels, otherwise a run of b + 1 unlit pixels.
"""
from __future__ import annotations

import re
from functools import lru_cache
from pathlib import Path

FONT_DIR = Path(__file__).parent / "firmware/.pio/libdeps/smalltv/TFT_eSPI/Fonts"

# font number -> (source file, symbol suffix, height, run-length encoded)
FONTS = {2: ("Font16.c", "f16", 16, False), 4: ("Font32rle.c", "f32", 26, True),
         7: ("Font7srle.c", "f7s", 48, True)}


def _bytes(body: str) -> list[int]:
    body = re.sub(r"//[^\n]*", "", body)
    return [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\b\d+\b", body)]


def _preprocess(src: str) -> str:
    """Resolve the files' simple #ifdef/#ifndef/#else/#endif blocks against their own #defines."""
    defined = set(re.findall(r"^\s*#define\s+(\w+)\s*$", src, re.M))
    out, stack = [], []                       # stack of "this branch is kept" flags
    for line in src.splitlines():
        m = re.match(r"\s*#(ifdef|ifndef|else|endif)\b\s*(\w*)", line)
        if m:
            kind, name = m.groups()
            if kind in ("ifdef", "ifndef"):
                stack.append((name in defined) == (kind == "ifdef"))
            elif kind == "else":
                stack[-1] = not stack[-1]
            else:
                stack.pop()
            continue
        if all(stack):
            out.append(line)
    return "\n".join(out)


@lru_cache(maxsize=None)
def load(font: int) -> dict:
    fname, sfx, height, rle = FONTS[font]
    src = re.sub(r"//[^\n]*", "", (FONT_DIR / fname).read_text())
    src = _preprocess(src)
    widths = _bytes(re.search(rf"widtbl_{sfx}\[96\]\s*=\s*\{{(.*?)\}};", src, re.S).group(1))
    glyphs = {}
    for code, body in re.findall(rf"chr_{sfx}_([0-9A-Fa-f]{{2}})\[\d*\]\s*=\s*\{{(.*?)\}};", src, re.S):
        glyphs[int(code, 16)] = _bytes(body)
    return {"w": widths, "h": height, "rle": rle, "g": glyphs}


def glyph_pixels(font: int, ch: str):
    """(width, set of lit (x, y)) for one character."""
    f = load(font)
    c = ord(ch)
    if c < 32 or c > 127:
        return 0, set()
    w, h = f["w"][c - 32], f["h"]
    data = f["g"].get(c, [])
    lit = set()
    if f["rle"]:
        i = 0
        for b in data:
            n = (b & 0x7F) + 1
            if b & 0x80:
                for k in range(n):
                    lit.add(((i + k) % w, (i + k) // w))
            i += n
    else:
        bpr = (w + 6) // 8
        for y in range(h):
            for k in range(bpr):
                if y * bpr + k >= len(data):
                    break
                b = data[y * bpr + k]
                for bit in range(8):
                    x = k * 8 + bit
                    if x < w and b & (0x80 >> bit):
                        lit.add((x, y))
    return w, lit


def text_width(s: str, font: int) -> int:
    f = load(font)
    return sum(f["w"][ord(c) - 32] for c in s if 32 <= ord(c) <= 127)


def height(font: int) -> int:
    return load(font)["h"]
