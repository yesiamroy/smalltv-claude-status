"""Claude Code hook: record each session's state for the SmallTV sender (claude_live.py).

Claude Code runs this on session and turn events (installed by `smalltv-sender.sh install-hooks`)
with the event's JSON on stdin. It writes one small file per session to ~/.claude/smalltv/ and
exits. It never prints anything: hook output can be added to Claude's context, and it costs no
tokens only if it stays silent. Any error is swallowed so a hook problem never disturbs a session.

The state names: working, waiting (needs you), done, idle.
"""
import json
import os
import sys
import time

STATE_DIR = os.environ.get("SMALLTV_STATE_DIR") or os.path.expanduser("~/.claude/smalltv/sessions")
ASK_TOOLS = {"AskUserQuestion", "ExitPlanMode"}   # tools that put a question to you


def main() -> None:
    data = json.load(sys.stdin)
    sid = data.get("session_id")
    ev = data.get("hook_event_name", "")
    if not sid:
        return
    path = os.path.join(STATE_DIR, f"{sid}.json")
    if ev == "SessionEnd":
        try:
            os.remove(path)
        except FileNotFoundError:
            pass
        return

    try:
        with open(path) as f:
            s = json.load(f)
    except (OSError, ValueError):
        s = {"state": "idle"}
    now = time.time()
    s["ts"] = now
    # The project's root folder (set by Claude Code for hooks), not wherever the shell is now.
    root = os.environ.get("CLAUDE_PROJECT_DIR") or data.get("cwd")
    if root:
        s["cwd"] = root
    tool = data.get("tool_name") or ""

    if ev == "SessionStart":
        s.setdefault("state", "idle")
    elif ev == "UserPromptSubmit":
        s.update(state="working", started=now, tool="")
        s.pop("why", None)
    elif ev == "PreToolUse":
        if tool in ASK_TOOLS:
            s.update(state="waiting", why="question")
        else:
            s.update(state="working", tool=tool)
            s.setdefault("started", now)
    elif ev in ("PostToolUse", "PostToolUseFailure", "PermissionDenied"):
        s.update(state="working")
        s.setdefault("started", now)
    elif ev == "PermissionRequest":
        s.update(state="waiting", why=f"allow {tool}?" if tool else "permission")
    elif ev == "Notification":
        # Installed only for the "Claude needs your input" notification types.
        s.update(state="waiting", why=s.get("why") if s.get("state") == "waiting" else "needs input")
    elif ev in ("Stop", "StopFailure"):
        started = s.get("started") or now
        s.update(state="done", finished=now, took=round(now - started), failed=ev == "StopFailure")
        s.pop("started", None)
        s.pop("why", None)
    elif ev == "Interrupt":
        s.update(state="idle")
        s.pop("started", None)
    else:
        return

    os.makedirs(STATE_DIR, exist_ok=True)
    tmp = f"{path}.{os.getpid()}.tmp"
    with open(tmp, "w") as f:
        json.dump(s, f)
    os.replace(tmp, path)                      # atomic: the sender never reads half a file


if __name__ == "__main__":
    try:
        main()
    except Exception:
        pass
