#!/usr/bin/env python3
"""Stream Claude status and usage to a SmallTV-Ultra running the live-2.x firmware.

Four times a second it sends one small UDP packet with:
  - the Claude Code state, from the files claude_hook.py writes per session
    (~/.claude/smalltv/sessions/): working, needs you, done, idle;
  - the plan's 5-hour and weekly usage, from the endpoint the Claude apps use
    (api.anthropic.com/api/oauth/usage), asked every 3 minutes with the login Claude Code keeps
    in the Keychain. The token never leaves this Mac; the device only gets the percentages;
  - whether the Mac is locked (the device turns its screen off).

    .venv/bin/python claude_live.py --host smalltv.local
    .venv/bin/python claude_live.py --print          # show the packets, send nothing
    .venv/bin/python claude_live.py --preview f.png  # draw the screen as it would look now

Packet: CC2 <local epoch> <locked> <state> <sessions> <secs> <done seq> <5h tenths %>
        <5h reset, local epoch> <week tenths %> <week reset> <usage age s> <5h run-out, local
        epoch> <project>|<detail>
state: 0 no sessions, 1 idle, 2 working, 3 needs you, 4 done. Unknown usage is -1, unknown
reset 0. <done seq> goes up by one when a turn of 30 s or more finishes (the device pulses once).
<5h run-out> is when the 5-hour usage reaches 100 % at the recent pace, sent only when that comes
before the reset; otherwise 0. (CC1 is the same without that field; firmware accepts both.)
"""
from __future__ import annotations

import argparse
import json
import os
import plistlib
import socket
import subprocess
import threading
import time
import unicodedata
from datetime import datetime
from pathlib import Path

import requests

PORT = 4210
DEFAULT_HOST = "smalltv.local"
STATE_DIR = Path(os.environ.get("SMALLTV_STATE_DIR") or Path.home() / ".claude/smalltv/sessions")
USAGE_URL = "https://api.anthropic.com/api/oauth/usage"
USAGE_EVERY_S = 180          # normal polling interval, as the menu-bar apps do
USAGE_AFTER_TURN_S = 20      # ask again this long after a turn finishes...
USAGE_MIN_GAP_S = 60         # ...but never more often than this
LOCK_CHECK_S = 1.0
RESOLVE_EVERY_S = 60.0
SESSIONS_EVERY_S = 0.5
WORKING_STALE_S = 20 * 60    # "working" with no hook event this long: the session is gone
WAITING_STALE_S = 4 * 3600
DONE_SHOW_S = 10 * 60        # "done" shows this long, then idle
FORGET_S = 24 * 3600         # session files untouched this long are deleted
PULSE_MIN_TURN_S = 30
FORECAST_SPAN_S = 45 * 60    # the run-out forecast fits the 5-hour readings of this long...
FORECAST_MIN_POINTS = 3      # ...once there are this many,
FORECAST_MIN_SPAN_S = 9 * 60 # spread over at least this long

S_NONE, S_IDLE, S_WORKING, S_WAITING, S_DONE = range(5)
PRIORITY = {S_WAITING: 4, S_WORKING: 3, S_DONE: 2, S_IDLE: 1}
STATE_NAMES = {S_NONE: "no sessions", S_IDLE: "idle", S_WORKING: "working",
               S_WAITING: "needs you", S_DONE: "done"}


def log(msg: str) -> None:
    print(f"{time.strftime('%Y-%m-%d %H:%M:%S')}  {msg}", flush=True)


def gmtoff() -> int:
    return time.localtime().tm_gmtoff


def screen_locked() -> bool:
    """True while the Mac's login session is locked (lock screen showing)."""
    try:
        out = subprocess.run(["ioreg", "-n", "Root", "-d1", "-a"],
                             capture_output=True, timeout=2, check=True).stdout
        return bool(plistlib.loads(out).get("IOConsoleLocked", False))
    except Exception:
        return False


def resolve(host: str) -> str | None:
    try:
        return socket.gethostbyname(host)
    except OSError:
        return None


def ascii_text(s: str, limit: int) -> str:
    """The device's fonts are ASCII only; '|' separates the packet's text fields."""
    s = "".join(c for c in unicodedata.normalize("NFKD", s) if not unicodedata.combining(c))
    s = "".join(c if 32 <= ord(c) < 127 and c != "|" else "?" for c in s)
    return s[:limit]


def dur(secs: float) -> str:
    secs = int(max(0, secs))
    if secs < 60:
        return f"{secs}s"
    if secs < 3600:
        return f"{secs // 60}m {secs % 60:02d}s"
    return f"{secs // 3600}h {secs % 3600 // 60:02d}m"


# ------------------------------------------------------------------------------- usage ---

class Usage:
    """Polls the subscription usage endpoint in a background thread."""

    def __init__(self, log_fn=log):
        self.log = log_fn
        self.lock = threading.Lock()
        self.h5 = self.w7 = None            # (percent, reset utc epoch)
        self.breakdown: list[tuple[str, int]] = []
        self.fetched_at = 0.0
        self.next_at = 0.0
        self.last_try = 0.0
        self.last_error = None
        self.wake = threading.Event()
        self.hist5: list[tuple[float, float, int]] = []   # (read at, percent, reset) this window

    def nudge(self) -> None:
        """A turn just finished: refresh soon so the device shows what it used."""
        with self.lock:
            self.next_at = min(self.next_at, time.time() + USAGE_AFTER_TURN_S)
        self.wake.set()

    @staticmethod
    def _token() -> str | None:
        out = subprocess.run(["security", "find-generic-password", "-s", "Claude Code-credentials", "-w"],
                             capture_output=True, text=True, timeout=10)
        if out.returncode != 0:
            return None
        return json.loads(out.stdout).get("claudeAiOauth", {}).get("accessToken")

    @staticmethod
    def _window(d: dict | None):
        if not d or d.get("utilization") is None:
            return None
        pct = d.get("utilization_precise", d["utilization"])
        reset = d.get("resets_at")
        reset_ts = int(datetime.fromisoformat(reset).timestamp()) if reset else 0
        return float(pct), reset_ts

    def fetch_once(self) -> float:
        """One request; returns seconds until the next one."""
        self.last_try = time.time()
        try:
            token = self._token()
            if not token:
                return self._fail("no Claude Code login in the Keychain", 600)
            r = requests.get(USAGE_URL, timeout=15, headers={
                "Authorization": f"Bearer {token}",
                "anthropic-beta": "oauth-2025-04-20",
                "User-Agent": "smalltv-usage/1.0",
            })
            if r.status_code == 401:
                return self._fail("login expired; Claude Code renews it the next time it runs", 300)
            if r.status_code == 429:
                return self._fail("rate limited by the usage endpoint", 600)
            r.raise_for_status()
            d = r.json()
            rows = (d.get("seven_day_breakdown") or {}).get("rows") or []
            with self.lock:
                self.h5 = self._window(d.get("five_hour"))
                self.w7 = self._window(d.get("seven_day"))
                self.breakdown = [(x.get("display_name", "?"), int(x.get("percent") or 0))
                                  for x in rows if x.get("percent")]
                self.fetched_at = time.time()
                self._record(self.h5, self.fetched_at)
            if self.last_error:
                self.log("usage: working again")
                self.last_error = None
            return USAGE_EVERY_S
        except Exception as e:
            return self._fail(f"{type(e).__name__}: {e}", 120)

    def _fail(self, msg: str, retry: float) -> float:
        if msg != self.last_error:
            self.log(f"usage: {msg}")
            self.last_error = msg
        return retry

    def run(self) -> None:
        while True:
            wait = self.fetch_once()
            with self.lock:
                self.next_at = time.time() + wait
            while True:
                with self.lock:
                    due = max(self.next_at, self.last_try + USAGE_MIN_GAP_S)
                left = due - time.time()
                if left <= 0:
                    break
                self.wake.wait(min(left, 30))
                self.wake.clear()

    def _record(self, h5, at: float) -> None:
        """Keep recent 5-hour readings of the current window (caller holds the lock)."""
        if not h5:
            return
        if self.hist5 and self.hist5[-1][2] != h5[1]:
            self.hist5.clear()                    # a new window started: old readings don't apply
        self.hist5.append((at, h5[0], h5[1]))
        self.hist5 = [r for r in self.hist5 if at - r[0] <= FORECAST_SPAN_S]

    def forecast(self) -> int:
        """UTC epoch when the 5-hour usage reaches 100 % at the recent pace, if that comes before
        the window resets; else 0. A least-squares line through the recent readings, so a pause
        flattens it and the warning fades within a few readings."""
        with self.lock:
            pts = list(self.hist5)
        if len(pts) < FORECAST_MIN_POINTS or pts[-1][0] - pts[0][0] < FORECAST_MIN_SPAN_S:
            return 0
        t0 = pts[0][0]
        xs = [p[0] - t0 for p in pts]
        ys = [p[1] for p in pts]
        mx, my = sum(xs) / len(xs), sum(ys) / len(ys)
        sxx = sum((x - mx) ** 2 for x in xs)
        slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx if sxx else 0.0  # % per s
        last_t, last_p, reset = pts[-1]
        if last_p >= 100:
            return int(last_t)
        if slope <= 0:
            return 0
        out = last_t + (100 - last_p) / slope
        return int(out) if reset and out < reset else 0

    def snapshot(self):
        with self.lock:
            return self.h5, self.w7, list(self.breakdown), self.fetched_at


# ---------------------------------------------------------------------------- sessions ---

class Sessions:
    def __init__(self):
        self.seen_finish: dict[str, float] = {}
        self.done_seq = 0
        self.primed = False

    def read(self) -> list[dict]:
        now = time.time()
        out = []
        for f in STATE_DIR.glob("*.json"):
            try:
                s = json.loads(f.read_text())
            except (OSError, ValueError):
                continue
            ts = s.get("ts", 0)
            if now - ts > FORGET_S:
                f.unlink(missing_ok=True)
                continue
            s["sid"] = f.stem
            state = {"working": S_WORKING, "waiting": S_WAITING, "done": S_DONE}.get(s.get("state"), S_IDLE)
            age = now - ts
            if (state == S_WORKING and age > WORKING_STALE_S) or (state == S_WAITING and age > WAITING_STALE_S):
                state = S_IDLE
            if state == S_DONE and now - s.get("finished", ts) > DONE_SHOW_S:
                state = S_IDLE
            s["code"] = state
            out.append(s)
        return out

    def turns_finished(self, sessions: list[dict]) -> bool:
        """Count newly finished long turns (one device pulse each). True if any turn finished."""
        any_new = False
        for s in sessions:
            fin = s.get("finished")
            if not fin or self.seen_finish.get(s["sid"]) == fin:
                continue
            self.seen_finish[s["sid"]] = fin
            if self.primed:                          # not for turns that ended before we started
                any_new = True
                if s.get("took", 0) >= PULSE_MIN_TURN_S:
                    self.done_seq += 1
        self.primed = True
        return any_new


def summarize(sessions: list[dict], breakdown) -> tuple[int, int, str, str, int]:
    """(state, session count, project, detail, secs) for the screen."""
    now = time.time()
    if not sessions:
        return S_NONE, 0, "", week_split(breakdown), 0
    top = max(sessions, key=lambda s: (PRIORITY[s["code"]], s.get("ts", 0)))
    st = top["code"]
    project = os.path.basename(top.get("cwd", "").rstrip("/")) or "session"
    secs = 0
    if st == S_WORKING:
        secs = int(now - top.get("started", now))
        detail = f"{top.get('tool') or 'thinking'}  {dur(secs)}"
    elif st == S_WAITING:
        detail = top.get("why") or "needs input"
    elif st == S_DONE:
        secs = int(top.get("took", 0))
        detail = "stopped: API error" if top.get("failed") else f"finished in {dur(secs)}"
    else:
        if len(sessions) > 1:
            project, detail = "", f"{len(sessions)} sessions open"
        else:
            detail = week_split(breakdown)
    return st, len(sessions), project, detail, secs


def week_split(breakdown) -> str:
    if not breakdown:
        return ""
    short = {"Claude Code": "Code", "Chats": "Chat"}
    return "week: " + "  ".join(f"{short.get(n, n)} {p}%" for n, p in breakdown[:3])


def packet(usage: Usage, sess: Sessions, locked: bool) -> tuple[bytes, dict]:
    sessions = sess.read()
    if sess.turns_finished(sessions):
        usage.nudge()
    h5, w7, breakdown, fetched = usage.snapshot()
    out = usage.forecast()
    st, n, project, detail, secs = summarize(sessions, breakdown)
    off = gmtoff()

    def win(w):
        if not w:
            return -1, 0
        return int(round(w[0] * 10)), (w[1] + off if w[1] else 0)

    h5p, h5r = win(h5)
    w7p, w7r = win(w7)
    age = int(time.time() - fetched) if fetched else -1
    fields = ["CC2", int(time.time()) + off, 1 if locked else 0, st, n, secs, sess.done_seq,
              h5p, h5r, w7p, w7r, age, out + off if out else 0, ascii_text(project, 40)]
    pkt = " ".join(map(str, fields)) + "|" + ascii_text(detail, 60)
    return pkt.encode(), {"state": st, "project": project, "detail": detail}


# -------------------------------------------------------------------------------- main ---

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default=DEFAULT_HOST)
    ap.add_argument("--hz", type=float, default=4, help="packets per second (default 4)")
    ap.add_argument("--log-every", type=float, default=600, metavar="SECONDS",
                    help="log a packet count this often; 0 logs only events (default 600)")
    ap.add_argument("--print", action="store_true", help="print packets instead of sending")
    ap.add_argument("--preview", metavar="PNG", help="draw the screen as it would look now, then exit")
    a = ap.parse_args()

    usage = Usage()
    sess = Sessions()
    if a.preview:
        usage.fetch_once()
        import claude_preview as cp
        pkt, _ = packet(usage, sess, False)
        cp.sheet([("now", cp.render(cp.parse(pkt.decode())))]).save(a.preview)
        print(pkt.decode())
        return 0
    threading.Thread(target=usage.run, daemon=True, name="usage").start()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    period = 1 / a.hz
    ip = None
    if not a.print:
        ip = resolve(a.host)
        while ip is None:
            log(f"can't resolve {a.host} yet, retrying in 10 s")
            time.sleep(10)
            ip = resolve(a.host)
        log(f"streaming Claude status to {a.host} ({ip}):{PORT} at {a.hz:g} Hz")

    n, last_log, last_resolve = 0, time.monotonic(), time.monotonic()
    locked, last_lock_check = False, 0.0
    last_state, last_pkt, last_sess_read, send_error = None, b"", 0.0, None
    try:
        while True:
            t0 = time.monotonic()
            if ip and t0 - last_resolve >= RESOLVE_EVERY_S:
                last_resolve = t0
                new_ip = resolve(a.host)
                if new_ip and new_ip != ip:
                    log(f"{a.host} moved from {ip} to {new_ip}")
                    ip = new_ip
            if t0 - last_lock_check >= LOCK_CHECK_S:
                was, locked, last_lock_check = locked, screen_locked(), t0
                if locked != was:
                    log("Mac locked: screen off" if locked else "Mac unlocked: screen on")
            if t0 - last_sess_read >= SESSIONS_EVERY_S or not last_pkt:
                last_sess_read = t0
                last_pkt, info = packet(usage, sess, locked)
                key = (info["state"], info["project"])
                if key != last_state:
                    log(f"claude: {STATE_NAMES[info['state']]}"
                        + (f" ({info['project']})" if info["project"] else ""))
                    last_state = key
            if a.print:
                print(last_pkt.decode(), flush=True)
            else:
                try:
                    sock.sendto(last_pkt, (ip, PORT))
                    n += 1
                    if send_error:
                        log("sending again")
                        send_error = None
                except OSError as e:
                    if str(e) != send_error:
                        send_error = str(e)
                        log(f"send error: {e}")
            if a.log_every and t0 - last_log >= a.log_every and not a.print:
                h5, w7, _, _ = usage.snapshot()
                out = usage.forecast()
                log(f"{n} packets sent  5h {h5[0] if h5 else '?':>5}%  week {w7[0] if w7 else '?':>5}%"
                    + (f"  5h runs out ~{time.strftime('%H:%M', time.localtime(out))}" if out else ""))
                last_log = t0
            time.sleep(max(0.0, period - (time.monotonic() - t0)))
    except KeyboardInterrupt:
        log("stopped")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
