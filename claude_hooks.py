#!/usr/bin/env python3
"""Add or remove the SmallTV status hooks in Claude Code's user settings (~/.claude/settings.json).

    .venv/bin/python claude_hooks.py install     # back up settings.json, then add the hooks
    .venv/bin/python claude_hooks.py uninstall   # remove only the hooks this script added
    .venv/bin/python claude_hooks.py status

The hooks run claude_hook.py, which records each session's state in ~/.claude/smalltv/ and prints
nothing, so they cost no tokens. They apply to every Claude Code session in every project. Every
other setting in the file is left as it is. New sessions pick the hooks up when they start;
sessions already running keep the settings they started with until they are restarted.
"""
from __future__ import annotations

import json
import shutil
import sys
import time
from pathlib import Path

PROJECT = Path(__file__).resolve().parent
SETTINGS = Path.home() / ".claude/settings.json"
MARK = "claude_hook.py"                 # how our entries are recognised
COMMAND = f'"{PROJECT}/.venv/bin/python" -I -S "{PROJECT}/{MARK}"'

# event -> matcher (None: the event takes no matcher)
EVENTS = {
    "SessionStart": None,
    "UserPromptSubmit": None,
    "PreToolUse": "*",
    "PostToolUse": "*",
    "PostToolUseFailure": "*",
    "PermissionRequest": "*",
    "PermissionDenied": "*",
    "Notification": "permission_prompt|elicitation_dialog|agent_needs_input",
    "Stop": None,
    "StopFailure": None,
    "Interrupt": None,
    "SessionEnd": None,
}


def ours(group: dict) -> bool:
    return any(MARK in h.get("command", "") for h in group.get("hooks", []))


def load() -> dict:
    return json.loads(SETTINGS.read_text()) if SETTINGS.exists() else {}


def save(d: dict) -> None:
    tmp = SETTINGS.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(d, indent=2) + "\n")
    json.loads(tmp.read_text())         # must still parse
    tmp.replace(SETTINGS)


def strip(d: dict) -> int:
    removed = 0
    hooks = d.get("hooks", {})
    for ev in list(hooks):
        keep = [g for g in hooks[ev] if not ours(g)]
        removed += len(hooks[ev]) - len(keep)
        if keep:
            hooks[ev] = keep
        else:
            del hooks[ev]
    if "hooks" in d and not d["hooks"]:
        del d["hooks"]
    return removed


def install() -> None:
    d = load()
    if SETTINGS.exists():
        backup = SETTINGS.with_name(f"settings.json.before-smalltv-{time.strftime('%Y%m%d-%H%M%S')}")
        shutil.copy2(SETTINGS, backup)
        print(f"Backed up to {backup}")
    strip(d)                             # reinstall cleanly
    hooks = d.setdefault("hooks", {})
    for ev, matcher in EVENTS.items():
        group = {"hooks": [{"type": "command", "command": COMMAND, "timeout": 5}]}
        if matcher is not None:
            group = {"matcher": matcher, **group}
        hooks.setdefault(ev, []).append(group)
    save(d)
    print(f"Added SmallTV hooks for {len(EVENTS)} events to {SETTINGS}.")
    print("New Claude Code sessions use them; restart running sessions to include them.")


def uninstall() -> None:
    d = load()
    n = strip(d)
    save(d)
    print(f"Removed {n} SmallTV hook entries from {SETTINGS}." if n else "No SmallTV hooks were installed.")


def status() -> None:
    hooks = load().get("hooks", {})
    found = [ev for ev, groups in hooks.items() if any(ours(g) for g in groups)]
    print(f"SmallTV hooks installed for {len(found)}/{len(EVENTS)} events" + (f": {', '.join(found)}" if found else ""))
    sd = Path.home() / ".claude/smalltv/sessions"
    files = sorted(sd.glob("*.json")) if sd.exists() else []
    print(f"Session files: {len(files)}")
    for f in files:
        s = json.loads(f.read_text())
        print(f"  {s.get('state', '?'):8} {Path(s.get('cwd', '')).name:24} {time.strftime('%H:%M:%S', time.localtime(s.get('ts', 0)))}")


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    {"install": install, "uninstall": uninstall, "status": status}.get(cmd, lambda: print(__doc__))()
