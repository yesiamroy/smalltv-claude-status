#!/bin/bash
# backup-flash.sh - save a complete copy of the SmallTV's 4 MB flash chip over Wi-Fi.
#
# Needs the live firmware, live-2.1 or later (it serves /flash.bin and /flash.md5). The copy holds
# everything: bootloader, firmware, the filesystem with the stock firmware's photos and settings,
# and the SDK's config sectors. It therefore contains the Wi-Fi settings: it's saved readable
# only by you, in backups/, which git ignores.
#
# Usage:
#   ./backup-flash.sh                 back up smalltv.local
#   SMALLTV_HOST=192.168.1.50 ./backup-flash.sh
#
# The download is checked against an MD5 the device computes itself; a mismatch is reported
# and the file kept with a .bad suffix.
#
# Restoring:
#   * Firmware only: upload any .bin to http://smalltv.local/update (stock or live).
#   * The whole chip, filesystem included: only over a serial adapter on the board's pads, with
#     esptool:  esptool.py --port /dev/cu.usbserial-XXXX write_flash 0x0 backups/<file>.bin
#     Layout (4 MB, eagle.flash.4m3m): 0x000000 bootloader + firmware (1 MB),
#     0x100000 LittleFS filesystem (3 MB), 0x3FB000 SDK RF calibration and Wi-Fi config.

set -euo pipefail

PROJECT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="${SMALLTV_HOST:-smalltv.local}"
OUT_DIR="$PROJECT/backups"

die() { echo "error: $*" >&2; exit 1; }

# Resolve once, then talk to the address: .local lookups can stall for seconds.
IP="$(dscacheutil -q host -a name "$HOST" | awk '/ip_address/{print $2; exit}')"
[ -n "$IP" ] || IP="$HOST"
V="$(curl -4 -s -m 5 "http://$IP/v.json" || true)"
[[ "$V" == *'"m":"SmallTV-Ultra"'* ]] || die "no SmallTV-Ultra answering at $HOST ($IP): ${V:-no answer}"
FW="$(sed -E 's/.*"v":"([^"]*)".*/\1/' <<<"$V")"
MAC="$(arp -n "$IP" 2>/dev/null | awk '{print $4}')"
echo "Device: $HOST ($IP), MAC ${MAC:-unknown}, firmware $FW"

EXPECT="$(curl -4 -s -m 30 -w '\n%{http_code}' "http://$IP/flash.md5")"
CODE="$(tail -n1 <<<"$EXPECT")"
[ "$CODE" = "200" ] || die "the device doesn't offer /flash.md5 (HTTP $CODE); it needs live-2.1 or later"
read -r MD5 SIZE <<<"$(head -n1 <<<"$EXPECT")"
echo "Flash: $SIZE bytes, MD5 on the device $MD5"

mkdir -p "$OUT_DIR"
chmod 700 "$OUT_DIR"
FILE="$OUT_DIR/smalltv-flash-$(date +%Y%m%d-%H%M%S)-$FW.bin"
umask 077
echo "Reading the flash (the screen pauses for about a minute)..."
curl -4 -s -m 180 -o "$FILE" "http://$IP/flash.bin" || die "download failed"

GOT_SIZE="$(stat -f %z "$FILE")"
GOT_MD5="$(md5 -q "$FILE")"
if [ "$GOT_SIZE" != "$SIZE" ] || [ "$GOT_MD5" != "$MD5" ]; then
  mv "$FILE" "$FILE.bad"
  die "check failed: got $GOT_SIZE bytes, MD5 $GOT_MD5; kept as $FILE.bad"
fi
cat > "${FILE%.bin}.txt" <<EOF
SmallTV-Ultra full flash backup
date      $(date '+%Y-%m-%d %H:%M:%S %Z')
host      $HOST ($IP)
mac       ${MAC:-unknown}
firmware  $FW
size      $SIZE
md5       $MD5
sha256    $(shasum -a 256 "$FILE" | awk '{print $1}')
EOF
echo "Saved and verified: $FILE"
