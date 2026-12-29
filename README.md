# SmallTV Claude status

Turn a GeekMagic SmallTV-Ultra into a desk display for Claude Code. It shows what Claude is
doing, makes the backlight breathe when Claude needs you, and shows how much of your plan's
usage is left in digits you can read across the room.

![The screen in its main states](docs/screens.png)

*Rendered on the Mac with the device's own fonts (`claude_preview.py`), using made-up data.*

## What it shows

- **Status:** Working (blue, with a line gliding along the band), Needs you (the band turns
  amber and the backlight breathes until you answer), Done (green, with one pulse after a turn
  of 30 s or more), Idle, No sessions. With several sessions open, the one that needs you wins.
- **Detail line:** the project, the tool running and for how long, what Claude is asking, or
  how long the last turn took.
- **Usage:** the 5-hour and weekly limits in large digits, with a bar, a tick showing how much
  of the window has gone by, and when it resets. Yellow from 75 %, red from 90 %.
- **Run-out forecast:** if your pace over the last 45 minutes would use up the 5-hour window
  before it resets, the reset line becomes "out ~6:40pm" (red when under 30 minutes away). At
  100 % it says when usage comes back.
- **Clock**, a red-only night mode, and screen-off while the Mac is locked.

## How it works

```
Claude Code ── hooks ──> ~/.claude/smalltv/sessions/*.json ─┐
                                                            ├─> claude_live.py ── UDP, 4/s ──> SmallTV (custom firmware)
Claude usage endpoint <── every 3 min, your Claude login ───┘
```

- **`claude_hook.py`** is a Claude Code hook. On each event (prompt, tool use, permission
  request, question, turn end) it writes one small file per session and exits in about 40 ms.
  It prints nothing, so it adds nothing to Claude's context and costs no tokens.
- **`claude_live.py`** is the sender. It combines the sessions, reads your usage, and sends a
  short text packet to the device four times a second. It runs at login as a LaunchAgent.
- **`firmware/`** is custom ESP8266 firmware (PlatformIO, TFT_eSPI) that draws everything on the
  device. Each part of the screen redraws only when it changes, so nothing flickers, and it
  never writes to flash during normal use.

The usage numbers come from `api.anthropic.com/api/oauth/usage`, the endpoint the Claude apps
use, called with the login Claude Code keeps in the macOS Keychain. **It isn't documented and
may change.** The token never leaves your Mac; the device only receives percentages and times.
The numbers include your claude.ai chats as well as Claude Code.

## Requirements

- A **GeekMagic SmallTV-Ultra** (ESP8266, 240×240). The SmallTV-Pro is a different board and
  won't run this firmware.
- **macOS** (the sender uses the Keychain, `ioreg` and launchd).
- **Claude Code** signed in with a claude.ai Pro or Max plan, for the usage numbers. Status works
  without them.
- Python 3.10 or later.

## Setup

```bash
git clone https://github.com/yesiamroy/smalltv-claude-status.git
cd smalltv-claude-status
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
```

### 1. Build the firmware

```bash
cd firmware && ../.venv/bin/pio run && cd ..
```

The result is `firmware/.pio/build/smalltv/firmware.bin`.

### 2. Flash it

> **Before you flash:** this replaces GeekMagic's firmware. To go back later you need their
> firmware image for your model, from GeekMagic's
> [smalltv-ultra repository](https://github.com/GeekMagicClock/smalltv-ultra). Note the version
> your device runs now (its `/v.json` page). The filesystem with your photos and settings is
> left as it is.

Upload the file on the stock firmware's update page, `http://<device-ip>/update`, or with curl:

```bash
curl -F "firmware=@firmware/.pio/build/smalltv/firmware.bin" http://<device-ip>/update
```

This was tested from stock firmware V9.0.54 and V9.0.55.

### 3. Connect it to Wi-Fi

The stock firmware keeps its Wi-Fi settings to itself, so after the first flash the device
probably can't connect and opens a hotspot instead. Join **SmallTV-Setup**, open
`http://192.168.4.1`, and enter your network. It restarts and appears as **`smalltv.local`**.
Later updates go through `http://smalltv.local/update` on this firmware.

### 4. Install the hooks and the sender

```bash
./smalltv-sender.sh install-hooks   # adds the hooks to ~/.claude/settings.json (backed up first)
./smalltv-sender.sh install         # starts the sender now and at every login
```

Restart any Claude Code sessions that were already running so they pick up the hooks. The first
time the sender reads your Claude login, macOS may ask you to allow access to the
"Claude Code-credentials" Keychain item.

## Everyday commands

```bash
./smalltv-sender.sh status      # running? device reachable? last log lines
./smalltv-sender.sh logs        # follow ~/Library/Logs/smalltv-sender.log
./smalltv-sender.sh hooks       # hooks installed? which sessions are recorded?
./smalltv-sender.sh restart     # after editing claude_live.py
./smalltv-sender.sh uninstall   # stop and remove the sender (install puts it back)
./smalltv-sender.sh uninstall-hooks
```

Preview the screen without the device:

```bash
.venv/bin/python claude_preview.py --demo states.png    # every state, made-up data
.venv/bin/python claude_live.py --preview now.png       # your current data
.venv/bin/python claude_live.py --print                 # print the packets, send nothing
```

The preview reads the fonts from the TFT_eSPI library that `pio run` downloads, so build the
firmware once first.

## Device settings

The device's page at `http://smalltv.local` has brightness, the 12/24-hour clock, screen-off when
the Mac is locked, night mode (hours, brightness, red-only colours), and a status section. The
same settings work as URLs:

| URL | Effect |
|---|---|
| `/set?brt=80` | daytime brightness (%) |
| `/set?night=22,7,10` or `night=off` | night mode from 22:00 to 7:00 at 10 % |
| `/set?nred=1` / `nred=0` | red-only colours at night |
| `/set?lock=1` / `lock=0` | screen off while the Mac is locked |
| `/set?wipe=60,20` or `wipe=off` | full-screen colour wipe every 60 min for 20 s |
| `/set?clean=60` / `clean=0` | colour cycle for 60 min, to fade image retention |
| `/update` | firmware upload; add `?md5=<32 hex>` to refuse a file that doesn't match |
| `/safemode` | restart into safe mode (to test it) |

## Screen protection and safety

- **Burn-in:** the whole layout shifts by up to 2 px every 3 minutes, a colour wipe runs every
  hour, and the screen turns black with the backlight off while the Mac is locked or after 5
  minutes without data.
- **Safe mode:** if the firmware fails to stay up for 60 s three boots in a row, it starts with
  only Wi-Fi, the status page and `/update`, and tries the normal firmware again after 10
  minutes. The last crash is shown on the status page.
- **Checked updates:** with an MD5, a bad upload installs nothing.
- **Backup:** `./backup-flash.sh` saves the whole 4 MB flash chip over Wi-Fi to `backups/` and
  checks it against an MD5 the device computes. The copy includes the Wi-Fi settings, so the
  folder is private and git ignores it. Writing a whole image back needs a serial adapter; the
  script's header explains how.

## Good to know

- The device's web pages are plain HTTP with no password, like the stock firmware's. Anyone on
  your network can change its settings or flash it.
- The hooks apply to every Claude Code session on the Mac. `uninstall-hooks` removes only the
  entries it added and leaves every other setting alone.
- The saved Claude Code login lasts a few hours, and using only the desktop app or your phone may
  not renew it. When it has expired, the sender runs `claude -p "/usage"`, which renews it and uses
  no tokens.
- If the login can't be renewed (the sign-in itself ends after a while), the SmallTV shows a
  full-screen alert with the breathing backlight until you run `claude auth login` on the Mac.
  Firmware older than live-2.3 shows it in the "Needs you" band instead. Being offline doesn't
  trigger it.
- Status (Working, Needs you, Done) comes only from Claude Code sessions on this Mac. Chats and
  your phone count towards the usage numbers, and when usage rises with no session active here, the
  detail line says "in use elsewhere" (up to about 3 minutes late).
- Packet format and timings are documented at the top of `claude_live.py`.

## Credits

Ideas and details borrowed from:
[giovi321/smalltv-mod](https://github.com/giovi321/smalltv-mod) (sigma-delta backlight, crash
record, atomic settings),
[GlanceBox](https://robinlanger.github.io/glancebox/) (boot guard, MD5-checked updates),
[twoarchi/smalltv-pro-mod](https://github.com/twoarchi/smalltv-pro-mod) (scheduled wipe),
[adrienbrault/geekmagic-hacs](https://github.com/adrienbrault/geekmagic-hacs) (red night theme),
and [ESPHome's device page](https://devices.esphome.io/devices/geekmagic-ultra/) (pins).
Drawing uses [TFT_eSPI](https://github.com/Bodmer/TFT_eSPI).

Not affiliated with Anthropic or GeekMagic. Flashing custom firmware is at your own risk.

## License

MIT, see [LICENSE](LICENSE).
