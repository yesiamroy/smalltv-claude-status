#!/usr/bin/env python3
"""Pixel-accurate preview of the SmallTV "Claude" screen (live-2.0 layout), drawn on the Mac with
the device's own fonts. This file is the layout spec the firmware's drawing code follows.

    .venv/bin/python claude_preview.py --demo out.png        # sheet of all states
    .venv/bin/python claude_preview.py --packet "CC1 ..." out.png
"""
from __future__ import annotations

import argparse
import math
import time

from PIL import Image, ImageDraw

import tft_fonts as tf

W = H = 240

DAY = {
    "bg": (0, 0, 0), "panel": (16, 18, 24), "track": (34, 38, 48), "text": (240, 240, 240),
    "muted": (140, 146, 156), "working": (0, 170, 255), "waiting": (255, 170, 0),
    "done": (0, 220, 120), "idle": (140, 146, 156), "use": (235, 125, 85),
    "warn": (255, 210, 0), "crit": (255, 50, 50), "tick": (240, 240, 240), "ink": (0, 0, 0),
}
NIGHT = {
    "bg": (0, 0, 0), "panel": (22, 0, 0), "track": (48, 0, 0), "text": (255, 24, 0),
    "muted": (150, 12, 0), "working": (255, 40, 0), "waiting": (255, 0, 0),
    "done": (200, 0, 0), "idle": (150, 12, 0), "use": (230, 30, 0),
    "warn": (255, 40, 0), "crit": (255, 0, 0), "tick": (255, 24, 0), "ink": (0, 0, 0),
}

STATES = {0: "No sessions", 1: "Idle", 2: "Working", 3: "Needs you", 4: "Done"}
STATE_KEY = {0: "idle", 1: "idle", 2: "working", 3: "waiting", 4: "done"}
WARN_PCT, CRIT_PCT = 75.0, 90.0          # Anthropic's own meter thresholds (from the usage API)


def parse(pkt: str) -> dict:
    head, _, tail = pkt.partition("|")
    t = head.split(" ")
    nf = 13 if t[0] == "CC2" else 12          # CC2 adds the 5-hour run-out time
    project = " ".join(t[nf:]).strip()
    return {
        "epoch": int(t[1]), "locked": t[2] == "1", "alert": t[2] == "2", "state": int(t[3]), "sessions": int(t[4]),
        "secs": int(t[5]), "done_seq": int(t[6]),
        "h5": int(t[7]) / 10, "h5r": int(t[8]), "w7": int(t[9]) / 10, "w7r": int(t[10]),
        "age": int(t[11]), "out": int(t[12]) if nf == 13 else 0, "project": project, "detail": tail,
    }


class Screen:
    def __init__(self, pal: dict):
        self.p = pal
        self.img = Image.new("RGB", (W, H), pal["bg"])
        self.d = ImageDraw.Draw(self.img)

    def rect(self, x, y, w, h, c):
        if w > 0 and h > 0:
            self.d.rectangle([x, y, x + w - 1, y + h - 1], fill=c)

    def rrect(self, x, y, w, h, r, c):
        self.d.rounded_rectangle([x, y, x + w - 1, y + h - 1], radius=r, fill=c)

    def circle(self, x, y, r, c):
        self.d.ellipse([x - r, y - r, x + r, y + r], fill=c)

    def text(self, s: str, x: int, y: int, datum: str, c, font: int = 2) -> int:
        w = tf.text_width(s, font)
        if datum[1] == "C":
            x -= w // 2
        elif datum[1] == "R":
            x -= w
        if datum[0] == "M":
            y -= tf.height(font) // 2
        cx = x
        for ch in s:
            gw, lit = tf.glyph_pixels(font, ch)
            for (px, py) in lit:
                if 0 <= cx + px < W and 0 <= y + py < H:
                    self.img.putpixel((cx + px, y + py), c)
            cx += gw
        return w


def fit(s: str, maxw: int, font: int = 2) -> str:
    if tf.text_width(s, font) <= maxw:
        return s
    while s and tf.text_width(s + "..", font) > maxw:
        s = s[:-1]
    return s + ".."


def clock(sc: Screen, epoch: int, hour12: bool = True):
    tm = time.gmtime(epoch)                    # epoch is already local
    hr = tm.tm_hour % 12 or 12 if hour12 else tm.tm_hour
    dw = tf.text_width("88", 7)
    cx, colon, mmx = 10, 10 + dw + 5, 10 + dw + 5 + 11
    if hour12 and hr < 10:
        sc.text(str(hr), cx + dw // 2, 6, "TL", sc.p["text"], 7)
    else:
        sc.text(f"{hr:02d}", cx, 6, "TL", sc.p["text"], 7)
    sc.text(f"{tm.tm_min:02d}", mmx, 6, "TL", sc.p["text"], 7)
    sc.rect(colon, 18, 5, 5, sc.p["text"])
    sc.rect(colon, 36, 5, 5, sc.p["text"])
    sc.text(time.strftime("%a", tm), 230, 6, "TR", sc.p["text"])
    sc.text(time.strftime("%d %b", tm), 230, 22, "TR", sc.p["text"])
    sc.text("AM" if tm.tm_hour < 12 else "PM", 230, 39, "TR", sc.p["text"])


def status_band(sc: Screen, s: dict, phase: float):
    p = sc.p
    st = s["state"]
    col = p[STATE_KEY[st]]
    x, y, w, h = 8, 60, 224, 38
    if st == 3:                                # needs you: solid amber band, black text
        sc.rrect(x, y, w, h, 8, col)
        fg, cnt = p["ink"], p["ink"]
    else:
        sc.rrect(x, y, w, h, 8, p["panel"])
        sc.circle(x + 18, y + h // 2, 7, col)
        fg, cnt = col, p["muted"]
    tx = x + 14 if st == 3 else x + 34
    sc.text(STATES[st], tx, y + 5, "TL", fg, 4)
    if s["sessions"] > 1:
        sc.text(f"{s['sessions']} open", x + w - 10, y + 11, "TR", cnt)
    if st == 2:                                # working: a short segment slides along the bottom
        seg = 44
        sx = x + 8 + int((w - 16 - seg) * (0.5 - 0.5 * math.cos(phase * 2 * math.pi)))
        sc.rect(sx, y + h - 5, seg, 2, col)


def detail(sc: Screen, s: dict):
    p = sc.p
    x, y, maxw = 10, 104, 220
    proj = fit(s["project"], 120) if s["project"] else ""
    used = 0
    if proj:
        used = sc.text(proj, x, y, "TL", p["text"]) + 8
    if s["detail"]:
        sc.text(fit(s["detail"], maxw - used), x + used, y, "TL", p["muted"])


def clock_text(epoch: int) -> str:
    tm = time.gmtime(epoch)
    h12 = tm.tm_hour % 12 or 12
    return (f"{h12}:{tm.tm_min:02d}" if tm.tm_min else f"{h12}") + ("am" if tm.tm_hour < 12 else "pm")


def usage_col(sc: Screen, x: int, label: str, pct: float, reset: int, window_s: int,
              now: int, stale: bool, week: bool, out: int = 0):
    p = sc.p
    cw = 108
    sc.text(label, x, 128, "TL", p["muted"])
    if pct < 0:
        sc.text("--", x, 146, "TL", p["muted"], 7)
        sc.rect(x, 200, cw, 8, p["track"])
        return
    if reset and now >= reset:                 # window ended since the last reading
        pct = 0.0
    c = p["crit"] if pct >= CRIT_PCT else p["warn"] if pct >= WARN_PCT else p["use"]
    if stale:
        c = p["muted"]
    num = str(int(pct + 0.5))
    nw = sc.text(num, x, 146, "TL", c, 7)
    if nw + tf.text_width("%", 4) <= cw:
        sc.text("%", x + nw + 2, 146 + 48 - 26, "TL", c, 4)
    # bar with a pace tick: how much of the window has gone by
    fw = 0 if pct <= 0 else max(8, int(cw * min(pct, 100) / 100))
    sc.rect(x, 200, cw, 8, p["track"])
    sc.rect(x, 200, fw, 8, c)
    if reset:
        start = reset - window_s
        frac = min(1.0, max(0.0, (now - start) / window_s))
        tx = x + int((cw - 2) * frac)
        sc.rect(tx, 196, 2, 16, p["tick"])
        rc = p["muted"]
        if now >= reset:
            txt = "reset"
        elif week:
            txt = time.strftime("%a ", time.gmtime(reset)) + clock_text(reset)
        else:
            left = reset - now
            txt = f"in {left // 3600}h {left % 3600 // 60:02d}m" if left >= 3600 else f"in {left // 60}m"
            if not stale and pct >= 100:
                txt, rc = "back " + clock_text(reset), p["crit"]
            elif not stale and out and out < reset:
                txt, rc = "out ~" + clock_text(out), p["crit"] if out - now < 1800 else p["warn"]
        sc.text(txt, x, 216, "TL", rc)


def login_alert(sc: Screen):
    """Full screen: the Claude login can't be renewed and needs you."""
    p = sc.p
    sc.rect(0, 0, W, H, p["waiting"])
    sc.circle(120, 48, 32, p["ink"])
    sc.rrect(116, 28, 9, 26, 4, p["waiting"])
    sc.circle(120, 65, 5, p["waiting"])
    sc.text("Claude login", 120, 92, "TC", p["ink"], 4)
    sc.text("has expired", 120, 120, "TC", p["ink"], 4)
    sc.text("On your Mac, run:", 120, 156, "TC", p["ink"])
    sc.rrect(10, 180, 220, 40, 8, p["ink"])
    sc.text("claude auth login", 120, 188, "TC", p["waiting"], 4)


def render(s: dict, night: bool = False, phase: float = 0.3) -> Image.Image:
    sc = Screen(NIGHT if night else DAY)
    if s["locked"]:
        return sc.img                          # black, backlight off
    if s["alert"]:
        login_alert(sc)
        return sc.img
    clock(sc, s["epoch"])
    status_band(sc, s, phase)
    detail(sc, s)
    stale = s["age"] < 0 or s["age"] > 15 * 60
    usage_col(sc, 8, "5-HOUR", s["h5"], s["h5r"], 5 * 3600, s["epoch"], stale, False, s["out"])
    usage_col(sc, 124, "WEEK", s["w7"], s["w7r"], 7 * 86400, s["epoch"], stale, True)
    return sc.img


def demo() -> list[tuple[str, Image.Image]]:
    now = int(time.time()) + time.localtime().tm_gmtoff
    h5r, w7r = now + 2 * 3600 + 57 * 60, now + 5 * 86400 + 1500

    def pk(state, sessions, h5, w7, project, det, h5r_=h5r, w7r_=w7r, age=40, out=0):
        return parse(f"CC2 {now} 0 {state} {sessions} 0 0 {int(h5*10)} {h5r_} {int(w7*10)} "
                     f"{w7r_} {age} {out} {project}|{det}")
    return [
        ("Working", render(pk(2, 3, 12.3, 11.4, "my-app", "Bash  2m 14s"))),
        ("Needs you (pulsing)", render(pk(3, 3, 12.3, 11.4, "my-app", "allow Bash?"))),
        ("Done", render(pk(4, 1, 48, 34, "my-website", "finished in 4m 10s"))),
        ("Idle, high use", render(pk(1, 2, 81, 93, "", "2 sessions open"))),
        ("Forecast: out before reset", render(pk(2, 1, 62, 30, "my-app", "Bash  4m 02s",
                                                 out=now + 2 * 3600 + 400))),
        ("Forecast: under 30 min", render(pk(2, 1, 91, 30, "my-app", "Edit  12s", out=now + 1200))),
        ("At the limit", render(pk(1, 1, 100, 34, "my-app", ""))),
        ("Night (red)", render(pk(2, 1, 12.3, 11.4, "my-app", "Edit  0m 41s"), night=True)),
    ]


def sheet(items, scale=2, pad=24) -> Image.Image:
    cw, ch = W * scale, H * scale
    out = Image.new("RGB", (pad + len(items) * (cw + pad), ch + pad * 2 + 20), (40, 40, 44))
    d = ImageDraw.Draw(out)
    for i, (name, img) in enumerate(items):
        x = pad + i * (cw + pad)
        out.paste(img.resize((cw, ch), Image.NEAREST), (x, pad + 20))
        d.text((x, pad - 2), name, fill=(220, 220, 220))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("--demo", action="store_true", help="draw every state on one sheet")
    ap.add_argument("--packet", help="draw this CC1 packet")
    ap.add_argument("--night", action="store_true")
    a = ap.parse_args()
    if a.packet:
        sheet([("packet", render(parse(a.packet), a.night))]).save(a.out)
    else:
        sheet(demo()).save(a.out)
    print(a.out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
