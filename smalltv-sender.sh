#!/bin/bash
# smalltv-sender.sh - run the SmallTV Claude sender automatically at login.
#
# The sender (claude_live.py) streams Claude Code's status and the plan's usage to the
# SmallTV-Ultra over UDP, four times a second, and tells the screen when the Mac is locked. This script installs it as a macOS
# LaunchAgent: launchd starts it when you log in and restarts it if it ever exits. Nothing runs
# as root and nothing is installed outside your home folder.
#
# Usage:
#   ./smalltv-sender.sh install     write the LaunchAgent and start it (also starts at every login)
#   ./smalltv-sender.sh uninstall   stop it and remove the LaunchAgent
#   ./smalltv-sender.sh status      is it running? last log lines, and can the device be reached?
#   ./smalltv-sender.sh logs        follow the log (Ctrl-C to stop watching; the sender keeps running)
#   ./smalltv-sender.sh restart     restart it, e.g. after editing claude_live.py
#   ./smalltv-sender.sh stop        stop it until the next login (or `start`)
#   ./smalltv-sender.sh start       start it again after `stop`
#   ./smalltv-sender.sh run         run in this terminal instead, with a log line every 10 s
#   ./smalltv-sender.sh install-hooks     add the Claude Code status hooks (~/.claude/settings.json)
#   ./smalltv-sender.sh uninstall-hooks   remove them again (nothing else in the file changes)
#   ./smalltv-sender.sh hooks             are they installed? which sessions are recorded?
#
# Settings (environment variables, read by `install` and `run`):
#   SMALLTV_HOST   device name or address   (default smalltv.local; the mDNS name follows the
#                                            device if its DHCP address changes)
#   SMALLTV_HZ     updates per second        (default 4)
#   Example: SMALLTV_HOST=192.168.1.50 ./smalltv-sender.sh install
#
# Files:
#   ~/Library/LaunchAgents/local.smalltv.sender.plist   the LaunchAgent (written by `install`)
#   ~/Library/Logs/smalltv-sender.log                   the log: start-up, lock/unlock, Claude
#                                                       state changes, usage errors, and a packet
#                                                       count every 10 minutes
#   ~/.claude/smalltv/sessions/                         one small file per Claude Code session,
#                                                       written by the hooks (claude_hook.py)
#
# Requirements: the project's virtualenv at .venv with requests (see README.md). The project folder
# must stay where it is: the LaunchAgent points at this folder by its full path. If you move it,
# run `install` again from the new place.

set -euo pipefail

LABEL="local.smalltv.sender"
PROJECT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PYTHON="$PROJECT/.venv/bin/python"
SENDER="$PROJECT/claude_live.py"
PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
LOG="$HOME/Library/Logs/smalltv-sender.log"
DOMAIN="gui/$(id -u)"
HOST="${SMALLTV_HOST:-smalltv.local}"
HZ="${SMALLTV_HZ:-4}"
LOG_EVERY=600        # seconds between packet-count lines in the log
LOG_MAX_BYTES=1048576

die() { echo "error: $*" >&2; exit 1; }

check_requirements() {
  [ -x "$PYTHON" ] || die "no virtualenv at $PROJECT/.venv (see README.md to create it)"
  [ -f "$SENDER" ] || die "claude_live.py not found in $PROJECT"
  "$PYTHON" -c "import requests" 2>/dev/null || die "requests missing: $PYTHON -m pip install requests"
}

is_loaded() { launchctl print "$DOMAIN/$LABEL" >/dev/null 2>&1; }

# Keep the log small: past 1 MB, keep only its last 1000 lines.
trim_log() {
  if [ -f "$LOG" ] && [ "$(stat -f %z "$LOG")" -gt "$LOG_MAX_BYTES" ]; then
    tail -n 1000 "$LOG" > "$LOG.tmp" && mv "$LOG.tmp" "$LOG"
  fi
}

write_plist() {
  mkdir -p "$(dirname "$PLIST")" "$(dirname "$LOG")"
  # KeepAlive restarts the sender if it exits; ThrottleInterval spaces restarts 10 s apart.
  # PYTHONUNBUFFERED makes log lines appear immediately.
  cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>$LABEL</string>
  <key>ProgramArguments</key>
  <array>
    <string>$PYTHON</string>
    <string>-u</string>
    <string>$SENDER</string>
    <string>--host</string>
    <string>$HOST</string>
    <string>--hz</string>
    <string>$HZ</string>
    <string>--log-every</string>
    <string>$LOG_EVERY</string>
  </array>
  <key>WorkingDirectory</key>
  <string>$PROJECT</string>
  <key>EnvironmentVariables</key>
  <dict>
    <key>PYTHONUNBUFFERED</key>
    <string>1</string>
  </dict>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>ThrottleInterval</key>
  <integer>10</integer>
  <key>StandardOutPath</key>
  <string>$LOG</string>
  <key>StandardErrorPath</key>
  <string>$LOG</string>
</dict>
</plist>
EOF
  plutil -lint "$PLIST" >/dev/null || die "the generated plist is invalid: $PLIST"
}

cmd_install() {
  check_requirements
  is_loaded && launchctl bootout "$DOMAIN/$LABEL" 2>/dev/null || true
  write_plist
  trim_log
  launchctl bootstrap "$DOMAIN" "$PLIST"
  echo "Installed and started: sends to $HOST at $HZ Hz, and starts at every login."
  echo "Log: $LOG"
  sleep 2
  cmd_status
}

cmd_uninstall() {
  if is_loaded; then launchctl bootout "$DOMAIN/$LABEL" && echo "Stopped."; fi
  if [ -f "$PLIST" ]; then rm "$PLIST" && echo "Removed $PLIST."; else echo "Not installed."; fi
  echo "The log is kept at $LOG (delete it by hand if you like)."
}

cmd_start() {
  [ -f "$PLIST" ] || die "not installed; run: $0 install"
  if is_loaded; then launchctl kickstart "$DOMAIN/$LABEL"; else launchctl bootstrap "$DOMAIN" "$PLIST"; fi
  echo "Started."
}

cmd_stop() {
  is_loaded || { echo "Not running."; return; }
  launchctl bootout "$DOMAIN/$LABEL"
  echo "Stopped until the next login (or: $0 start)."
}

cmd_restart() {
  [ -f "$PLIST" ] || die "not installed; run: $0 install"
  trim_log
  if is_loaded; then launchctl kickstart -k "$DOMAIN/$LABEL"; else launchctl bootstrap "$DOMAIN" "$PLIST"; fi
  echo "Restarted."
}

cmd_status() {
  if is_loaded; then
    local info pid state
    info="$(launchctl print "$DOMAIN/$LABEL")"
    state="$(awk -F' = ' '/^\tstate = /{print $2; exit}' <<<"$info")"
    pid="$(awk -F' = ' '/^\tpid = /{print $2; exit}' <<<"$info")"
    echo "Sender: ${state:-unknown}${pid:+ (pid $pid)}"
  elif [ -f "$PLIST" ]; then
    echo "Sender: installed but not running (start it: $0 start)"
  else
    echo "Sender: not installed (install it: $0 install)"
  fi
  local v
  v="$(curl -4 -s -m 3 "http://$HOST/v.json" || true)"   # -4: .local names stall ~5 s on IPv6
  echo "Device: ${v:-no answer from $HOST}"
  if [ -f "$LOG" ]; then echo "Last log lines:"; tail -n 5 "$LOG" | sed 's/^/  /'; fi
}

cmd_logs() {
  [ -f "$LOG" ] || die "no log yet at $LOG"
  tail -n 20 -f "$LOG"
}

cmd_run() {
  check_requirements
  is_loaded && echo "note: the LaunchAgent is also running; stop it first ($0 stop) to avoid two senders." >&2
  exec "$PYTHON" -u "$SENDER" --host "$HOST" --hz "$HZ"
}

case "${1:-}" in
  install) cmd_install ;;
  uninstall) cmd_uninstall ;;
  start) cmd_start ;;
  stop) cmd_stop ;;
  restart) cmd_restart ;;
  status) cmd_status ;;
  logs) cmd_logs ;;
  run) cmd_run ;;
  install-hooks) "$PYTHON" "$PROJECT/claude_hooks.py" install ;;
  uninstall-hooks) "$PYTHON" "$PROJECT/claude_hooks.py" uninstall ;;
  hooks) "$PYTHON" "$PROJECT/claude_hooks.py" status ;;
  *) sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
