// SmallTV-Ultra live firmware: Claude status and usage.
//
// The Mac (claude_live.py) sends a small text packet over UDP (port 4210) four times a second
// and this firmware draws everything on the device: a clock, what Claude Code is doing (working,
// needs you, done, idle) and the plan's 5-hour and weekly usage. The backlight breathes while
// Claude needs you and pulses once when a long turn finishes.
// Settings (brightness, night mode, clock format, wipe) are saved to a small file in the
// existing LittleFS only when changed; auto-format is disabled so stock files are never wiped.
//
// Safety net (so the device can always be re-flashed over Wi-Fi):
//   * /update      - firmware upload (field "firmware"), same URL as stock, so the official
//                    GeekMagic .bin can be flashed back the same way. POST /update?md5=<32 hex>
//                    verifies the file's MD5 before it is installed; a mismatch installs nothing.
//   * Safe mode    - boot guard: if the firmware fails to stay up for 60 s three boots in a row
//                    (crash, watchdog), the next boot starts only Wi-Fi + web + /update. With
//                    Wi-Fi up it retries the normal firmware by itself after 10 minutes.
//   * Crash record - the last crash (cause, address, uptime, time) survives the restart in RTC
//                    memory and is shown on the status page.
//   * Wi-Fi        - reuses the credentials the SDK already has saved. If it can't connect in
//                    20 s it opens an open hotspot "SmallTV-Setup" (http://192.168.4.1) with a
//                    Wi-Fi form and /update.
//   * /wifisave?s=&p=  - change network (same URL as stock).
//   * /flash.bin   - read-only copy of the whole flash chip (bootloader, firmware, filesystem with
//                    the stock photos and settings, SDK config). backup-flash.sh saves it and
//                    checks it against /flash.md5. It holds the Wi-Fi settings, so keep it private.

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <Updater.h>
#include <ESP8266mDNS.h>
#include <WiFiUdp.h>
#include <LittleFS.h>
#include <TFT_eSPI.h>
#include <time.h>
#include <sigma_delta.h>

#define FW_VERSION "live-2.3"
#define HOSTNAME "smalltv"
#define BL_PIN 5          // backlight, active low
#define UDP_PORT 4210
#define STALE_MS 5000
#define USAGE_OLD_S 900               // usage read longer ago than this is shown grey
#define WAIT_PULSE_MS 2000            // needs you: one breath every 2 s
#define DONE_PULSE_MS 1600            // a long turn finished: one breath
#define SLEEP_MS (5 * 60 * 1000UL)    // backlight off after 5 min without data
#define SHIFT_MS (3 * 60 * 1000UL)    // move the whole layout every 3 min (anti image retention)
#define CLEAN_STEP_MS 4000            // colour change interval in clean mode
#define SAVE_DELAY_MS 3000            // write settings this long after the last change
#define PREVIEW_MS 3000               // show a slider level briefly even if it is not active now
#define SETTINGS_FILE "/live.cfg"
#define SETTINGS_TMP "/live.tmp"
#define SAVE_RETRY_MS 60000UL         // a failed settings write is tried again after this
#define SAFE_RETRY_MS (10 * 60 * 1000UL)   // safe mode with Wi-Fi: try the normal firmware again
#define BL_SD_PRESCALER 79            // sigma-delta clock 80 MHz / 80 = 1 MHz (see applyBacklight)

TFT_eSPI tft;
ESP8266WebServer server(80);
WiFiUDP udp;

uint16_t C_BG, C_PANEL, C_TRACK, C_TEXT, C_MUTED, C_WORK, C_WAIT, C_DONE, C_USE, C_WARN, C_CRIT, C_TICK, C_INK;

bool redPalette = false;             // palette currently in use

// Day: saturated colours on pure black. Night (idea from adrienbrault/geekmagic-hacs): one red
// ramp, told apart by intensity only, which is the least light and easiest on dark-adapted eyes.
void setPalette(bool red) {
  redPalette = red;
  C_BG = TFT_BLACK;
  C_INK = TFT_BLACK;
  if (red) {
    C_PANEL = tft.color565(22, 0, 0);
    C_TRACK = tft.color565(48, 0, 0);
    C_TEXT = tft.color565(255, 24, 0);
    C_MUTED = tft.color565(150, 12, 0);
    C_WORK = tft.color565(255, 40, 0);
    C_WAIT = tft.color565(255, 0, 0);
    C_DONE = tft.color565(200, 0, 0);
    C_USE = tft.color565(230, 30, 0);
    C_WARN = tft.color565(255, 40, 0);
    C_CRIT = tft.color565(255, 0, 0);
    C_TICK = C_TEXT;
  } else {
    C_PANEL = tft.color565(16, 18, 24);
    C_TRACK = tft.color565(34, 38, 48);
    C_TEXT = tft.color565(240, 240, 240);
    C_MUTED = tft.color565(140, 146, 156);
    C_WORK = tft.color565(0, 170, 255);
    C_WAIT = tft.color565(255, 170, 0);
    C_DONE = tft.color565(0, 220, 120);
    C_USE = tft.color565(235, 125, 85);   // clay; yellow from 75 %, red from 90 % (Anthropic's meter)
    C_WARN = tft.color565(255, 210, 0);
    C_CRIT = tft.color565(255, 50, 50);
    C_TICK = C_TEXT;
  }
}

enum { S_NONE, S_IDLE, S_WORKING, S_WAITING, S_DONE };

struct Claude {
  uint32_t epoch;           // Mac local time, seconds
  int state, sessions, secs;
  uint32_t doneSeq;         // goes up when a long turn finishes
  int h5, w7;               // usage in tenths of a percent, -1 unknown
  uint32_t h5r, w7r;        // when each window resets, Mac local time, 0 unknown
  int age;                  // seconds since the Mac read the usage, -1 never
  uint32_t h5out;           // 5-hour run-out at the recent pace, if before the reset; else 0
  char project[41], detail[61];
} cc;

bool haveData = false, apMode = false, wasStale = true, seqKnown = false;
uint32_t lastPacketMs = 0, epochAtMs = 0, packets = 0, donePulseMs = 0;
uint32_t lastClockMs = 0;
int brightness = 80;                 // daytime level, set with /set?brt=
bool nightEn = true;                 // night dimming
int nightStartMin = 22 * 60, nightEndMin = 7 * 60, nightBrt = 10;   // minutes after midnight
bool hour12 = true;                  // 12-hour clock with AM/PM
bool lockOff = true;                 // screen off while the Mac is locked
bool nightRed = true;                // red-only colours during night mode
bool macLocked = false;              // from the sender's last packet
bool loginAlert = false;             // same: the Claude login needs renewing by hand
bool alertShown = false;             // the full-screen login alert is on the panel
bool screenIsOff = false;            // panel blanked (black) and backlight off
uint32_t minHeap = 0xFFFFFFFF;       // lowest free heap seen since boot
int blLevel = -1;                    // level currently applied to the pin
int previewLevel = 0;
uint32_t previewUntilMs = 0, saveDueMs = 0;
int clockX, colonX, mmX, digitW;

// Pixel shift: the whole layout moves by up to 2 px so no pixel shows the same thing for hours.
const int8_t SHIFTS[][2] = {{0, 0}, {1, 1}, {2, 0}, {1, -1}, {0, -2}, {-1, -1}, {-2, 0}, {-1, 1}, {0, 2}};
int ox = 0, oy = 0, shiftIdx = 0;
uint32_t lastShiftMs = 0;

// Clean mode: full-screen colour cycle to help existing image retention fade.
uint32_t cleanUntilMs = 0, lastCleanStepMs = 0;
int cleanIdx = 0;
bool cleaning() { return cleanUntilMs && (int32_t)(cleanUntilMs - millis()) > 0; }

// Scheduled wipe (idea from twoarchi/smalltv-pro-mod): a short colour cycle every N minutes,
// aligned to the clock (60 = on the hour). Set with /set?wipe=60,20 or wipe=off.
int wipeEvery = 60, wipeSec = 20;
long lastWipeSlot = -1;

void drawWaitingBody();
void redrawAll();

// ---------------------------------------------------------------- boot guard ---
// Counter in RTC user memory (survives restarts, not power loss). The first 128 bytes of
// user RTC memory belong to the OTA bootloader command, so we use block 64 (byte 256).
#define BOOT_MAGIC 0x534D5456UL      // "SMTV"
#define BOOT_RTC_BLOCK 64
#define SAFE_AFTER 3                 // failed boots in a row before safe mode
#define HEALTHY_MS 60000UL           // a boot that stays up this long counts as good

struct BootState { uint32_t magic, failed; };
bool safeMode = false, healthyMarked = false;
uint32_t bootCount = 0, resetReason = 0;

void writeBoot(uint32_t failed) {
  BootState b = {BOOT_MAGIC, failed};
  ESP.rtcUserMemoryWrite(BOOT_RTC_BLOCK, (uint32_t *)&b, sizeof b);
}

void bootGuard() {
  resetReason = ESP.getResetInfoPtr()->reason;
  BootState b;
  if (!ESP.rtcUserMemoryRead(BOOT_RTC_BLOCK, (uint32_t *)&b, sizeof b) || b.magic != BOOT_MAGIC) b.failed = 0;
  // Power-on or reset pin: a fresh start, never safe mode. Everything else (exception,
  // watchdog, software restart after an update or /reboot) is counted.
  bool fresh = resetReason == REASON_DEFAULT_RST || resetReason == REASON_EXT_SYS_RST;
  bootCount = fresh ? 1 : b.failed + 1;
  safeMode = !fresh && bootCount > SAFE_AFTER;
  writeBoot(bootCount);
}

void checkHealthy() {
  if (!healthyMarked && millis() > HEALTHY_MS) { healthyMarked = true; writeBoot(0); }
}

const char *resetName() {
  switch (resetReason) {
    case REASON_DEFAULT_RST: return "power on";
    case REASON_WDT_RST: return "hardware watchdog";
    case REASON_EXCEPTION_RST: return "crash";
    case REASON_SOFT_WDT_RST: return "software watchdog";
    case REASON_SOFT_RESTART: return "restart";
    case REASON_EXT_SYS_RST: return "reset pin";
    default: return "other";
  }
}

// ------------------------------------------------------------- crash record ---
// The core calls custom_crash_callback() on an exception, software watchdog, abort or out of
// memory, just before it restarts. We copy the essentials to RTC memory (block 72, clear of the
// OTA command at 0..31 and the boot counter at 64) so the status page can show them after the
// restart. The record stays until the next crash; a power cut erases it. A hardware watchdog
// runs no callback, so only the reset reason shows for that.
#define CRASH_MAGIC 0x43525348UL     // "CRSH"
#define CRASH_RTC_BLOCK 72

struct CrashRec {
  uint32_t magic, reason, exccause, epc1, excvaddr, uptimeS, localTime;
  char fw[16];
};
CrashRec lastCrash;
bool haveCrash = false;

extern "C" void custom_crash_callback(struct rst_info *ri, uint32_t, uint32_t) {
  CrashRec r;
  r.magic = CRASH_MAGIC;
  r.reason = ri->reason;
  r.exccause = ri->exccause;
  r.epc1 = ri->epc1;
  r.excvaddr = ri->excvaddr;
  r.uptimeS = millis() / 1000;
  r.localTime = haveData ? cc.epoch + (millis() - epochAtMs) / 1000 : 0;
  strncpy(r.fw, FW_VERSION, sizeof r.fw);
  r.fw[sizeof r.fw - 1] = 0;
  ESP.rtcUserMemoryWrite(CRASH_RTC_BLOCK, (uint32_t *)&r, sizeof r);
}

void readCrash() {
  haveCrash = ESP.rtcUserMemoryRead(CRASH_RTC_BLOCK, (uint32_t *)&lastCrash, sizeof lastCrash) &&
              lastCrash.magic == CRASH_MAGIC;
  if (haveCrash) lastCrash.fw[sizeof lastCrash.fw - 1] = 0;
}

String crashText() {
  const CrashRec &c = lastCrash;
  String s;
  switch (c.reason) {
    case REASON_EXCEPTION_RST: s = "exception " + String(c.exccause); break;
    case REASON_SOFT_WDT_RST: s = "software watchdog"; break;
    case 253: s = "stack overflow"; break;
    case 254: s = "abort / out of memory"; break;
    default: s = "reason " + String(c.reason);
  }
  char a[40];
  if (c.reason == REASON_EXCEPTION_RST || c.reason == REASON_SOFT_WDT_RST) {
    snprintf(a, sizeof a, " at 0x%08x, addr 0x%08x", c.epc1, c.excvaddr);
    s += a;
  }
  s += ", up " + String(c.uptimeS / 3600) + "h " + String(c.uptimeS / 60 % 60) + "m, " + c.fw;
  if (c.localTime) {
    time_t t = c.localTime;
    strftime(a, sizeof a, "%a %d %b %H:%M", gmtime(&t));
    s += String(", ") + a;
  }
  return s;
}

// ------------------------------------------------------------------ helpers ---

// Backlight on the chip's hardware sigma-delta generator (idea from giovi321/smalltv-mod).
// analogWrite() is software PWM at 1 kHz, timed by an interrupt that Wi-Fi can delay, which
// shows as flicker at low levels. The generator needs no interrupt. Its clock is set to 1 MHz,
// so even the sparsest duty pulses at about 3.9 kHz. Fully off and fully on are not
// sigma-delta: the pin is detached and held at a fixed level, since the generator can't make a
// clean constant output. The pin is active low, so the HIGH share is the dark share.
void applyBacklight(int pct) {
  pct = constrain(pct, 0, 100);
  if (pct == blLevel) return;
  blLevel = pct;
  int steps = (pct * 255 + 50) / 100;   // light share, 0..255
  if (steps == 0 || steps == 255) {
    sigmaDeltaDetachPin(BL_PIN);
    pinMode(BL_PIN, OUTPUT);
    digitalWrite(BL_PIN, steps == 0 ? HIGH : LOW);
    return;
  }
  uint32_t high = 255 - steps;                             // dark share, 1..254
  sigmaDeltaWrite(0, (uint8_t)((high * 256 + 127) / 255)); // duty first, then attach
  if (!sigmaDeltaIsPinAttached(BL_PIN)) sigmaDeltaAttachPin(BL_PIN, 0);
}

int localMinute() {   // minutes after local midnight
  uint32_t t = cc.epoch + (millis() - epochAtMs) / 1000;
  return (t % 86400) / 60;
}

bool isNight() {
  if (!nightEn || !haveData || nightStartMin == nightEndMin) return false;
  int m = localMinute();
  return nightStartMin > nightEndMin ? (m >= nightStartMin || m < nightEndMin)
                                     : (m >= nightStartMin && m < nightEndMin);
}

bool asleep() {   // no data for a while: Mac asleep or sender stopped
  uint32_t since = haveData ? millis() - lastPacketMs : millis();
  return since > SLEEP_MS;
}

// Screen off: Mac locked (if enabled) or no data for 5 min. The panel is filled black as well
// as the backlight turned off, so no picture is held on the pixels while it is off.
bool wantScreenOff() { return (lockOff && macLocked) || asleep(); }

// One breath: full level, down to a quarter, back to full, as phase goes 0 -> 1. Dimming rather
// than brightening keeps the pulse visible at any brightness setting.
float breathe(float phase) { return 0.25f + 0.75f * (0.5f + 0.5f * cosf(phase * 2 * PI)); }

bool claudeLive();

int pulsed(int level) {
  uint32_t now = millis();
  if (claudeLive() && cc.state == S_WAITING)
    return (int)(level * breathe((now % WAIT_PULSE_MS) / (float)WAIT_PULSE_MS) + 0.5f);
  if (donePulseMs && now - donePulseMs < DONE_PULSE_MS)
    return (int)(level * breathe((now - donePulseMs) / (float)DONE_PULSE_MS) + 0.5f);
  donePulseMs = 0;
  return level;
}

void updateBacklight() {
  if (screenIsOff) applyBacklight(0);
  else if (previewUntilMs && (int32_t)(previewUntilMs - millis()) > 0) applyBacklight(previewLevel);
  else {
    int level = isNight() ? nightBrt : brightness;   // the wipe runs at this level too, unpulsed
    applyBacklight(cleaning() ? level : pulsed(level));
  }
}

void setBacklight(int pct) {
  brightness = constrain(pct, 0, 100);
  updateBacklight();
}

void preview(int level) {
  previewLevel = level;
  previewUntilMs = millis() + PREVIEW_MS;
  updateBacklight();
}

// ----------------------------------------------------------------- settings ---

void markDirty() { saveDueMs = millis() + SAVE_DELAY_MS; }

bool mountFS() {
  LittleFSConfig cfg;
  cfg.setAutoFormat(false);   // never format: the stock firmware's photos and settings live here
  LittleFS.setConfig(cfg);
  return LittleFS.begin();
}

void loadSettings() {
  if (!mountFS()) return;
  File f = LittleFS.open(SETTINGS_FILE, "r");
  if (f) {
    while (f.available()) {
      String line = f.readStringUntil('\n');
      int eq = line.indexOf('=');
      if (eq < 0) continue;
      String k = line.substring(0, eq);
      int v = line.substring(eq + 1).toInt();
      if (k == "brt") brightness = constrain(v, 0, 100);
      else if (k == "nen") nightEn = v;
      else if (k == "ns") nightStartMin = constrain(v, 0, 1439);
      else if (k == "ne") nightEndMin = constrain(v, 0, 1439);
      else if (k == "nb") nightBrt = constrain(v, 0, 100);
      else if (k == "h12") hour12 = v;
      else if (k == "we") wipeEvery = constrain(v, 0, 1440);
      else if (k == "ws") wipeSec = constrain(v, 4, 600);
      else if (k == "lk") lockOff = v;
      else if (k == "nr") nightRed = v;
    }
    f.close();
  }
  LittleFS.end();
}

// Atomic save (idea from giovi321/smalltv-mod): write a temporary file, check its size, then
// rename it over the old one. A power cut mid-write leaves the previous settings intact.
bool saveSettings() {
  char buf[160];
  int len = snprintf(buf, sizeof buf, "brt=%d\nnen=%d\nns=%d\nne=%d\nnb=%d\nh12=%d\nwe=%d\nws=%d\nlk=%d\nnr=%d\n",
                     brightness, nightEn, nightStartMin, nightEndMin, nightBrt, hour12, wipeEvery, wipeSec,
                     lockOff, nightRed);
  if (len <= 0 || len >= (int)sizeof buf || !mountFS()) return false;
  bool ok = false;
  File f = LittleFS.open(SETTINGS_TMP, "w");
  if (f) {
    size_t w = f.write((const uint8_t *)buf, len);
    f.flush();
    ok = w == (size_t)len && f.size() == (size_t)len;
    f.close();
    if (ok) ok = LittleFS.rename(SETTINGS_TMP, SETTINGS_FILE);
    if (!ok) LittleFS.remove(SETTINGS_TMP);
  }
  LittleFS.end();
  return ok;
}

void serviceSave(uint32_t now) {
  if (!saveDueMs || (int32_t)(now - saveDueMs) < 0) return;
  saveDueMs = saveSettings() ? 0 : now + SAVE_RETRY_MS;   // a failed write is kept and retried
}

String hhmm(int m) {
  char b[6];
  snprintf(b, sizeof b, "%02d:%02d", m / 60, m % 60);
  return b;
}

int parseHHMM(const String &v, int fallback) {
  int h, m;
  if (sscanf(v.c_str(), "%d:%d", &h, &m) == 2 && h >= 0 && h < 24 && m >= 0 && m < 60) return h * 60 + m;
  return fallback;
}

// Fills and text below add the layout shift (ox, oy) themselves.
void rect(int x, int y, int w, int h, uint16_t c) {
  if (w > 0 && h > 0) tft.fillRect(x + ox, y + oy, w, h, c);
}

// Text is drawn with its background colour, so it overwrites what was there without a flash.
// `pad` widens the cleared area to that many pixels. Returns the text's width.
int text(const String &s, int x, int y, uint8_t datum, uint16_t fg, int pad, uint8_t font = 2, int bg = -1) {
  tft.setTextDatum(datum);
  tft.setTextColor(fg, bg < 0 ? C_BG : (uint16_t)bg);
  tft.setTextPadding(pad);
  int w = tft.drawString(s, x + ox, y + oy, font);
  tft.setTextPadding(0);
  return w;
}

String fit(String s, int maxw, uint8_t font = 2) {
  if (tft.textWidth(s, font) <= maxw) return s;
  while (s.length() && tft.textWidth(s + "..", font) > maxw) s.remove(s.length() - 1);
  return s + "..";
}

uint32_t nowEpoch() { return cc.epoch + (millis() - epochAtMs) / 1000; }

bool fresh() { return haveData && millis() - lastPacketMs <= STALE_MS; }
bool claudeLive() { return fresh(); }

// ------------------------------------------------------------------ drawing ---
// Layout (240x240). claude_preview.py draws the same screen on the Mac with these fonts.
//   y   6- 54  clock (7-segment), day, date and AM/PM on the right
//   y  60- 98  status band: dot and state (font 4), session count on the right
//   y 104-120  detail line: project, then what Claude is doing
//   y 128-230  usage columns, 5-hour and week: label, big %, bar with pace tick, reset time
// Each part remembers what it last drew and redraws only when that changes.

#define BX 8
#define BY 60
#define BW 224
#define BH 38
#define CW 108                        // usage column width
#define STRIPE_W 44

const char *STATE_NAMES[] = {"No sessions", "Idle", "Working", "Needs you", "Done"};

int shownState = -2, shownSessions = -1, detailEnd = 0, stripeX = -1;
String shownDetail;
uint32_t lastStripeMs = 0;
struct ColShown { bool valid; int pct, fill, tick; uint16_t col, rcol; String reset; } shownCol[2];

void invalidate() {
  shownState = -2;
  shownSessions = -1;
  shownDetail = "\x01";
  detailEnd = 0;
  stripeX = -1;
  shownCol[0].valid = shownCol[1].valid = false;
}

uint16_t stateColor(int s) {
  switch (s) {
    case S_WORKING: return C_WORK;
    case S_WAITING: return C_WAIT;
    case S_DONE: return C_DONE;
    default: return C_MUTED;
  }
}

void drawClock() {
  if (alertShown) return;              // the login alert covers the whole screen
  if (!haveData) {
    text("--:--", clockX, 6, TL_DATUM, C_MUTED, 0, 7);
    return;
  }
  time_t t = nowEpoch();
  struct tm *tm = gmtime(&t);   // epoch is already local
  char hh[3], mm[3], wday[8], date[12];
  int hr = tm->tm_hour;
  if (hour12) { hr %= 12; if (hr == 0) hr = 12; }
  snprintf(mm, sizeof mm, "%02d", tm->tm_min);
  strftime(wday, sizeof wday, "%a", tm);
  strftime(date, sizeof date, "%d %b", tm);
  if (hour12 && hr < 10) {   // no leading zero: blank the first digit slot so the clock doesn't jump
    rect(clockX, 6, digitW, 48, C_BG);
    text(String(hr), clockX + digitW, 6, TL_DATUM, C_TEXT, 0, 7);
  } else {
    snprintf(hh, sizeof hh, "%02d", hr);
    text(hh, clockX, 6, TL_DATUM, C_TEXT, 0, 7);
  }
  text(mm, mmX, 6, TL_DATUM, C_TEXT, 0, 7);
  uint16_t colon = (tm->tm_sec % 2 == 0) ? C_TEXT : C_BG;   // blinking colon
  rect(colonX, 18, 5, 5, colon);
  rect(colonX, 36, 5, 5, colon);
  // Right column, three lines beside the clock. Padding is 66 px so the cleared box
  // (x 164-230) never reaches the minutes, which end at x ~154.
  text(wday, 230, 6, TR_DATUM, C_TEXT, 66);
  text(date, 230, 22, TR_DATUM, C_TEXT, 66);
  text(hour12 ? (tm->tm_hour < 12 ? "AM" : "PM") : " ", 230, 39, TR_DATUM, C_TEXT, 66);
}

void drawBand(bool live) {
  int s = live ? cc.state : -1;
  int n = live ? cc.sessions : 0;
  if (s == shownState && n == shownSessions) return;
  shownState = s;
  shownSessions = n;
  stripeX = -1;
  uint16_t col = s < 0 ? C_MUTED : stateColor(s);
  bool solid = s == S_WAITING;                  // needs you: the whole band in the state colour
  uint16_t bg = solid ? col : C_PANEL, fg = solid ? C_INK : col;
  tft.fillRoundRect(BX + ox, BY + oy, BW, BH, 8, bg);
  if (!solid) tft.fillCircle(BX + 18 + ox, BY + BH / 2 + oy, 7, col);
  text(s < 0 ? "No data" : STATE_NAMES[s], solid ? BX + 14 : BX + 34, BY + 5, TL_DATUM, fg, 0, 4, bg);
  if (n > 1) text(String(n) + " open", BX + BW - 10, BY + 11, TR_DATUM, solid ? C_INK : C_MUTED, 0, 2, bg);
}

// Working: a short line glides back and forth along the bottom of the band. Only its edges are
// redrawn, so it moves without flicker.
void animateStripe(uint32_t now) {
  if (alertShown || shownState != S_WORKING || now - lastStripeMs < 40) return;
  lastStripeMs = now;
  const int span = BW - 16 - STRIPE_W, y = BY + BH - 5;
  float ph = (now % 2400) / 2400.0f;
  int x = BX + 8 + (int)(span * (0.5f - 0.5f * cosf(ph * 2 * PI)));
  if (x == stripeX) return;
  int d = x - stripeX;
  if (stripeX < 0 || abs(d) >= STRIPE_W) {
    if (stripeX >= 0) rect(stripeX, y, STRIPE_W, 2, C_PANEL);
    rect(x, y, STRIPE_W, 2, C_WORK);
  } else if (d > 0) {
    rect(stripeX, y, d, 2, C_PANEL);
    rect(stripeX + STRIPE_W, y, d, 2, C_WORK);
  } else {
    rect(x + STRIPE_W, y, -d, 2, C_PANEL);
    rect(x, y, -d, 2, C_WORK);
  }
  stripeX = x;
}

void drawDetail(bool live) {
  String p = live ? String(cc.project) : String();
  String d = live ? String(cc.detail) : String(haveData ? "Mac stopped sending" : "");
  String key = p + "|" + d;
  if (key == shownDetail) return;
  shownDetail = key;
  const int X = 10, Y = 104, MAXW = 220;
  int x = X;
  if (p.length()) {
    x += text(fit(p, 120), x, Y, TL_DATUM, C_TEXT, 0);
    rect(x, Y, 8, 16, C_BG);
    x += 8;
  }
  if (d.length()) x += text(fit(d, X + MAXW - x), x, Y, TL_DATUM, C_MUTED, 0);
  if (x < detailEnd) rect(x, Y, detailEnd - x, 16, C_BG);   // clear what the old text left
  detailEnd = x;
}

// "6:40pm", "7pm" or "18:40", for a Mac local epoch.
String clockText(uint32_t epoch) {
  time_t t = epoch;
  struct tm *tm = gmtime(&t);
  char b[12];
  int h = tm->tm_hour;
  if (!hour12) snprintf(b, sizeof b, "%02d:%02d", h, tm->tm_min);
  else if (tm->tm_min) snprintf(b, sizeof b, "%d:%02d%s", h % 12 ? h % 12 : 12, tm->tm_min, h < 12 ? "am" : "pm");
  else snprintf(b, sizeof b, "%d%s", h % 12 ? h % 12 : 12, h < 12 ? "am" : "pm");
  return b;
}

String resetText(uint32_t reset, uint32_t now, bool week) {
  if (now >= reset) return "reset";
  char b[20];
  if (week) {
    time_t t = reset;
    char d[4];
    strftime(d, sizeof d, "%a", gmtime(&t));
    return String(d) + " " + clockText(reset);
  }
  unsigned long left = reset - now;
  if (left >= 3600) snprintf(b, sizeof b, "in %luh %02lum", left / 3600, left % 3600 / 60);
  else snprintf(b, sizeof b, "in %lum", max(1UL, left / 60));
  return b;
}

void drawUsage(int i, bool live) {
  const int X = i ? 124 : 8;
  int tenths = i ? cc.w7 : cc.h5;
  uint32_t reset = i ? cc.w7r : cc.h5r;
  uint32_t win = i ? 7UL * 86400 : 5UL * 3600;
  uint32_t now = nowEpoch();
  bool known = haveData && tenths >= 0;
  float pct = known ? tenths / 10.0f : 0;
  if (known && reset && now >= reset) pct = 0;              // the window ended since the last reading
  bool old = !live || cc.age < 0 || cc.age > USAGE_OLD_S;
  uint16_t c = !known || old ? C_MUTED : pct >= 90 ? C_CRIT : pct >= 75 ? C_WARN : C_USE;
  int shownPct = known ? (int)(pct + 0.5f) : -1;
  int fill = pct <= 0 ? 0 : max(8, (int)(CW * min(pct, 100.0f) / 100.0f));
  int tick = -1;
  String rs;
  uint16_t rc = C_MUTED;
  if (known && reset) {
    float frac = constrain(((long)now - ((long)reset - (long)win)) / (float)win, 0.0f, 1.0f);
    tick = X + (int)((CW - 2) * frac);
    rs = resetText(reset, now, i == 1);
    // 5-hour: at the limit, say when it comes back; on pace to run out before the reset, say
    // when (red if within 30 min). Only with fresh usage data.
    if (i == 0 && !old && now < reset) {
      if (pct >= 100) { rs = "back " + clockText(reset); rc = C_CRIT; }
      else if (cc.h5out && cc.h5out < reset) {
        rs = "out ~" + clockText(cc.h5out);
        rc = (long)cc.h5out - (long)now < 1800 ? C_CRIT : C_WARN;
      }
    }
  }
  ColShown &s = shownCol[i];
  if (s.valid && s.pct == shownPct && s.col == c && s.fill == fill && s.tick == tick && s.reset == rs && s.rcol == rc) return;
  bool full = !s.valid;
  s = {true, shownPct, fill, tick, c, rc, rs};

  if (full) text(i ? "WEEK" : "5-HOUR", X, 128, TL_DATUM, C_MUTED, 0);
  int nw = text(known ? String(shownPct) : String("--"), X, 146, TL_DATUM, c, CW, 7);   // pad clears the column
  if (known && nw + 2 + tft.textWidth("%", 4) <= CW) text("%", X + nw + 2, 146 + 22, TL_DATUM, c, 0, 4);
  rect(X, 200, fill, 8, c);
  rect(X + fill, 200, CW - fill, 8, C_TRACK);
  rect(X - 1, 196, CW + 3, 4, C_BG);                         // the tick's ends above and below the bar
  rect(X - 1, 208, CW + 3, 4, C_BG);
  if (tick >= 0) rect(tick, 196, 2, 16, C_TICK);
  text(rs, X, 216, TL_DATUM, rc, CW);
}

// Full screen: the Claude login can't be renewed and needs you. The backlight breathes too,
// because the sender sends the "needs you" state along with it.
void drawLoginAlert() {
  tft.fillScreen(C_WAIT);
  tft.fillCircle(120 + ox, 48 + oy, 32, C_INK);
  tft.fillRoundRect(116 + ox, 28 + oy, 9, 26, 4, C_WAIT);
  tft.fillCircle(120 + ox, 65 + oy, 5, C_WAIT);
  text("Claude login", 120, 92, TC_DATUM, C_INK, 0, 4, C_WAIT);
  text("has expired", 120, 120, TC_DATUM, C_INK, 0, 4, C_WAIT);
  text("On your Mac, run:", 120, 156, TC_DATUM, C_INK, 0, 2, C_WAIT);
  tft.fillRoundRect(10 + ox, 180 + oy, 220, 40, 8, C_INK);
  text("claude auth login", 120, 188, TC_DATUM, C_WAIT, 0, 4, C_INK);
}

void drawBody() {
  bool live = fresh();
  bool alert = live && loginAlert;
  if (alert != alertShown) {
    alertShown = alert;
    if (alert) {
      drawLoginAlert();
    } else {                             // fixed: bring the dashboard back
      tft.fillScreen(C_BG);
      invalidate();
      drawClock();
    }
  }
  if (alert) return;
  drawBand(live);
  drawDetail(live);
  drawUsage(0, live);
  drawUsage(1, live);
}

void redrawAll() {
  tft.fillScreen(C_BG);
  invalidate();
  alertShown = false;                    // drawBody() draws it again if it is still needed
  if (!haveData) drawWaitingBody();
  else drawBody();
  drawClock();
}

void nextShift() {
  shiftIdx = (shiftIdx + 1) % (sizeof(SHIFTS) / sizeof(SHIFTS[0]));
  ox = SHIFTS[shiftIdx][0];
  oy = SHIFTS[shiftIdx][1];
  redrawAll();
}

void cleanStep() {
  const uint16_t cols[] = {TFT_WHITE, TFT_RED, TFT_GREEN, TFT_BLUE, TFT_BLACK, TFT_WHITE, TFT_CYAN, TFT_MAGENTA, TFT_YELLOW, TFT_BLACK};
  const uint16_t reds[] = {TFT_RED, TFT_BLACK, 0x7800, TFT_BLACK, TFT_RED};   // night: no white flashes
  int n = redPalette ? sizeof(reds) / sizeof(reds[0]) : sizeof(cols) / sizeof(cols[0]);
  cleanIdx %= n;
  tft.fillScreen(redPalette ? reds[cleanIdx] : cols[cleanIdx]);
  cleanIdx = (cleanIdx + 1) % n;
}

void drawWaitingBody() {
  rect(0, 60, 240, 180, C_BG);
  text("Waiting for the Mac", 120, 112, TC_DATUM, C_MUTED, 0);
  text("claude_live.py", 120, 132, TC_DATUM, C_TEXT, 0);
  text("http://" HOSTNAME ".local", 120, 176, TC_DATUM, C_MUTED, 0);
  text(FW_VERSION, 120, 214, TC_DATUM, C_TRACK, 0);
}

// -------------------------------------------------------------------- input ---

// CC2 <epoch> <locked> <state> <sessions> <secs> <done seq> <5h tenths> <5h reset> <week tenths>
//     <week reset> <usage age> <5h run-out> <project, may hold spaces>|<detail>  (claude_live.py)
// CC1 is the same without <5h run-out>; both are accepted. <locked> is 2 for the login alert.
void parsePacket(char *buf) {
  const char *detail = "";
  char *bar = strchr(buf, '|');
  if (bar) { *bar = 0; detail = bar + 1; }
  char *tok[13];
  int n = 0, need = 12;
  char *p = buf;
  while (n < need) {
    while (*p == ' ') p++;
    if (!*p) break;
    tok[n++] = p;
    while (*p && *p != ' ') p++;
    if (*p) *p++ = 0;
    if (n == 1) {
      if (strcmp(tok[0], "CC2") == 0) need = 13;
      else if (strcmp(tok[0], "CC1") != 0) return;
    }
  }
  if (n < need) return;
  while (*p == ' ') p++;
  cc.epoch = strtoul(tok[1], nullptr, 10);
  macLocked = atoi(tok[2]) == 1;
  loginAlert = atoi(tok[2]) == 2;
  cc.state = constrain(atoi(tok[3]), 0, 4);
  cc.sessions = atoi(tok[4]);
  cc.secs = atoi(tok[5]);
  uint32_t seq = strtoul(tok[6], nullptr, 10);
  cc.h5 = atoi(tok[7]);
  cc.h5r = strtoul(tok[8], nullptr, 10);
  cc.w7 = atoi(tok[9]);
  cc.w7r = strtoul(tok[10], nullptr, 10);
  cc.age = atoi(tok[11]);
  cc.h5out = need == 13 ? strtoul(tok[12], nullptr, 10) : 0;
  strlcpy(cc.project, p, sizeof cc.project);
  strlcpy(cc.detail, detail, sizeof cc.detail);
  // A long turn finished: pulse once. Only an increase counts, so a restarted sender (which
  // counts from 0 again) doesn't trigger one.
  if (seqKnown && seq > cc.doneSeq) donePulseMs = millis() | 1;
  cc.doneSeq = seq;
  seqKnown = true;
  epochAtMs = millis();
  lastPacketMs = epochAtMs;
  packets++;
  if (!haveData) {
    haveData = true;
    rect(0, 56, 240, 184, C_BG);
    invalidate();
  }
}

// ---------------------------------------------------------------------- web ---

String row(const String &label, const String &control) {
  return "<div class=row><label>" + label + "</label>" + control + "</div>";
}

String slider(const char *key, int v, const char *out) {
  return "<input type=range min=0 max=100 value=" + String(v) + " oninput=\"s('" + key + "',this.value,'" + out +
         "')\"><output id=" + out + ">" + String(v) + "%</output>";
}

void handleRoot() {
  String h;
  h.reserve(4200);
  h += F("<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
         "<title>SmallTV live</title><style>"
         "body{font-family:system-ui;max-width:440px;margin:1.5em auto;padding:0 1em;color:#222;background:#fff}"
         "fieldset{border:1px solid #ddd;border-radius:10px;margin:0 0 1em;padding:.4em 1em .8em}"
         "legend{font-weight:600;padding:0 .3em}.row{display:flex;align-items:center;gap:.7em;margin:.6em 0}"
         ".row label{width:7em;flex:none}input[type=range]{flex:1}output{width:3em;text-align:right}"
         "#st{font-size:.9em;color:#555;line-height:1.6}a{color:#0a66c2}"
         "@media(prefers-color-scheme:dark){body{background:#111;color:#ddd}fieldset{border-color:#333}#st{color:#aaa}a{color:#6ab0ff}}"
         "</style><h2>SmallTV live</h2>");
  if (safeMode)
    h += F("<p style='background:#fde2e1;color:#8a1c1c;padding:.7em 1em;border-radius:8px'><b>Safe mode.</b> "
           "The firmware failed to start 3 times in a row, so only Wi-Fi and updates are running. "
           "Upload a fixed or stock firmware below, or reboot to try the normal firmware again. "
           "It also tries again by itself 10 minutes after starting.</p>");

  h += F("<fieldset><legend>Display</legend>");
  h += row("Brightness", slider("brt", brightness, "ob"));
  h += row("Clock", String("<select onchange=\"s('h12',this.value)\"><option value=1") + (hour12 ? " selected" : "") +
                    ">12-hour</option><option value=0" + (hour12 ? "" : " selected") + ">24-hour</option></select>");
  h += row("Mac locked", String("<label style='width:auto'><input type=checkbox") + (lockOff ? " checked" : "") +
                         " onchange=\"s('lock',this.checked?1:0)\"> Screen off</label>");
  h += F("</fieldset><fieldset><legend>Night mode</legend>");
  h += row("Enabled", String("<input type=checkbox") + (nightEn ? " checked" : "") +
                      " onchange=\"s('nen',this.checked?1:0)\">");
  h += row("From", "<input type=time value=" + hhmm(nightStartMin) + " onchange=\"s('ns',this.value)\">");
  h += row("Until", "<input type=time value=" + hhmm(nightEndMin) + " onchange=\"s('ne',this.value)\">");
  h += row("Brightness", slider("nbrt", nightBrt, "on"));
  h += row("Colours", String("<label style='width:auto'><input type=checkbox") + (nightRed ? " checked" : "") +
                      " onchange=\"s('nred',this.checked?1:0)\"> Red only</label>");
  h += F("</fieldset>");

  h += F("<fieldset><legend>Status</legend><div id=st>");
  h += "Firmware " FW_VERSION " &middot; " + (apMode ? WiFi.softAPIP() : WiFi.localIP()).toString();
  h += "<br>Data: " + String(packets) + " packets, last " +
       (haveData ? String((millis() - lastPacketMs) / 1000) + " s ago" : String("never"));
  if (haveData) {
    h += "<br>Claude: " + String(STATE_NAMES[cc.state]) + ", " + String(cc.sessions) + " session" + (cc.sessions == 1 ? "" : "s");
    h += "<br>Usage: 5-hour " + (cc.h5 < 0 ? String("?") : String(cc.h5 / 10.0f, 1) + "%") + ", week " +
         (cc.w7 < 0 ? String("?") : String(cc.w7 / 10.0f, 1) + "%") +
         (cc.age < 0 ? String(", not read yet") : ", read " + String(cc.age / 60) + " min ago");
  }
  h += "<br>Backlight now " + String(blLevel) + "%" + (isNight() ? " (night)" : "") +
       (macLocked ? " (Mac locked)" : "") + (asleep() ? " (asleep)" : "");
  h += "<br>Wipe " + (wipeEvery ? "every " + String(wipeEvery) + " min for " + String(wipeSec) + " s" : String("off"));
  h += F("<br>Sleeps after 5 min without data &middot; layout shifts every 3 min");
  if (cleaning()) h += "<br><b>Clean cycle running, " + String((cleanUntilMs - millis()) / 60000 + 1) + " min left</b>";
  h += "<br>Free memory " + String(ESP.getFreeHeap()) + " B (lowest " + String(minHeap) + " B)";
  h += "<br>Last start: " + String(resetName()) + (safeMode ? ", safe mode" : "");
  if (haveCrash) h += "<br>Last crash: " + crashText();
  h += F("</div><p><a href='/update'>Firmware update</a> &middot; <a href='/reboot'>Reboot</a></p></fieldset>"
         "<fieldset><legend>Wi-Fi</legend><form action='/wifisave'>"
         "<div class=row><label>Network</label><input name=s></div>"
         "<div class=row><label>Password</label><input name=p type=password></div>"
         "<input type=submit value='Save and reboot'></form></fieldset>"
         "<script>let t={};function s(k,v,o){if(o)document.getElementById(o).textContent=v+'%';"
         "clearTimeout(t[k]);t[k]=setTimeout(()=>fetch('/set?'+k+'='+encodeURIComponent(v)),80)}</script>");
  server.send(200, "text/html", h);
}

void handleSet() {
  bool clockChanged = false;
  if (server.hasArg("brt")) {
    setBacklight(server.arg("brt").toInt());
    if (isNight()) preview(brightness);
    markDirty();
  }
  if (server.hasArg("nbrt")) {           // night brightness: preview it for a moment
    nightBrt = constrain(server.arg("nbrt").toInt(), 0, 100);
    preview(nightBrt);
    markDirty();
  }
  if (server.hasArg("nen")) { nightEn = server.arg("nen").toInt(); markDirty(); }
  if (server.hasArg("ns")) { nightStartMin = parseHHMM(server.arg("ns"), nightStartMin); markDirty(); }
  if (server.hasArg("ne")) { nightEndMin = parseHHMM(server.arg("ne"), nightEndMin); markDirty(); }
  if (server.hasArg("h12")) { hour12 = server.arg("h12").toInt(); clockChanged = true; markDirty(); }
  if (server.hasArg("lock")) { lockOff = server.arg("lock").toInt(); markDirty(); }
  if (server.hasArg("nred")) { nightRed = server.arg("nred").toInt(); markDirty(); }
  if (server.hasArg("night")) {          // legacy: night=22,7,10  or  night=off
    String v = server.arg("night");
    int a, b, c;
    if (v == "off") nightEn = false;
    else if (sscanf(v.c_str(), "%d,%d,%d", &a, &b, &c) == 3) {
      nightStartMin = constrain(a, 0, 23) * 60; nightEndMin = constrain(b, 0, 23) * 60;
      nightBrt = constrain(c, 0, 100); nightEn = true;
    }
    markDirty();
  }
  if (server.hasArg("wipe")) {           // wipe=EVERY_MIN,SECONDS  or  wipe=off
    String v = server.arg("wipe");
    int a, b;
    if (v == "off") wipeEvery = 0;
    else if (sscanf(v.c_str(), "%d,%d", &a, &b) == 2) { wipeEvery = constrain(a, 1, 1440); wipeSec = constrain(b, 4, 600); }
    markDirty();
  }
  if (server.hasArg("clean")) {          // clean=MINUTES (0 stops)
    int m = constrain(server.arg("clean").toInt(), 0, 720);
    bool was = cleaning();
    cleanUntilMs = m ? millis() + m * 60000UL : 0;
    if (m) { cleanIdx = 0; lastCleanStepMs = 0; }
    else if (was && !screenIsOff) redrawAll();
  }
  if (clockChanged && !cleaning() && !screenIsOff) redrawAll();
  updateBacklight();
  server.send(200, "text/plain", "OK");
}

void handleWifiSave() {
  String s = server.arg("s"), p = server.arg("p");
  if (s.isEmpty()) { server.send(400, "text/plain", "missing s"); return; }
  server.send(200, "text/plain", "Saved, rebooting");
  delay(300);
  WiFi.persistent(true);
  WiFi.mode(WIFI_STA);
  WiFi.begin(s.c_str(), p.c_str());
  delay(1000);
  ESP.restart();
}

// ------------------------------------------------------------------- backup ---
// The whole flash chip, read 4 KB at a time. The display pauses while it runs: the MD5 and the
// download together take about 50 s.
#define FLASH_CHUNK 4096

uint32_t flashSize() { return ESP.getFlashChipRealSize(); }

void handleFlashBin() {
  uint32_t size = flashSize();
  uint8_t *buf = (uint8_t *)malloc(FLASH_CHUNK);   // malloc is 4-byte aligned, as flashRead needs
  if (!buf) { server.send(503, "text/plain", "out of memory"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=smalltv-flash.bin");
  server.setContentLength(size);
  server.send(200, "application/octet-stream", "");
  for (uint32_t off = 0; off < size; off += FLASH_CHUNK) {
    if (!ESP.flashRead(off, (uint32_t *)buf, FLASH_CHUNK)) break;   // a short file fails the check
    if (server.client().write(buf, FLASH_CHUNK) != FLASH_CHUNK) break;
    yield();
  }
  free(buf);
}

void handleFlashMd5() {
  uint32_t size = flashSize();
  uint8_t *buf = (uint8_t *)malloc(FLASH_CHUNK);
  if (!buf) { server.send(503, "text/plain", "out of memory"); return; }
  MD5Builder md5;
  md5.begin();
  bool ok = true;
  for (uint32_t off = 0; off < size && ok; off += FLASH_CHUNK) {
    ok = ESP.flashRead(off, (uint32_t *)buf, FLASH_CHUNK);
    md5.add(buf, FLASH_CHUNK);
    yield();
  }
  free(buf);
  if (!ok) { server.send(500, "text/plain", "flash read failed"); return; }
  md5.calculate();
  server.send(200, "text/plain", md5.toString() + " " + String(size) + "\n");
}

// ------------------------------------------------------------------- update ---

String updateErr;

void handleUpdatePage() {
  server.send(200, "text/html", F(
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Firmware update</title><body style='font-family:system-ui;max-width:440px;margin:1.5em auto;padding:0 1em'>"
    "<h2>Firmware update</h2><form id=f method=POST enctype=multipart/form-data>"
    "<p><input type=file name=firmware accept='.bin,.bin.gz' required></p>"
    "<p>MD5 checksum (optional, 32 hex characters)<br><input id=m size=36 placeholder='leave blank to skip the check'></p>"
    "<p><input type=submit value=Update></p></form>"
    "<p style='color:#777'>With a checksum, the file is verified before it's installed; a mismatch changes nothing.</p>"
    "<script>f.onsubmit=()=>{let v=m.value.trim();f.action='/update'+(v?'?md5='+encodeURIComponent(v):'')}</script>"));
}

void handleUpdateUpload() {
  HTTPUpload &up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    updateErr = "";
    WiFiUDP::stopAll();
    String md5 = server.arg("md5");
    md5.trim();
    uint32_t space = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    if (md5.length() && md5.length() != 32) updateErr = "MD5 must be 32 hex characters";
    else if (!Update.begin(space, U_FLASH)) updateErr = Update.getErrorString();
    else if (md5.length()) Update.setMD5(md5.c_str());
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!updateErr.length() && Update.write(up.buf, up.currentSize) != up.currentSize)
      updateErr = Update.getErrorString();
  } else if (up.status == UPLOAD_FILE_END) {
    if (!updateErr.length() && !Update.end(true)) updateErr = Update.getErrorString();
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.end();
    updateErr = "upload aborted";
  }
  yield();
}

void handleUpdateDone() {
  if (updateErr.length() || Update.hasError()) {
    if (!updateErr.length()) updateErr = Update.getErrorString();
    server.send(500, "text/plain", "Update failed, nothing installed: " + updateErr);
    udp.begin(UDP_PORT);   // keep running the current firmware
    return;
  }
  server.send(200, "text/html", F("<META http-equiv=\"refresh\" content=\"15;URL=/\">Update Success! Rebooting..."));
  delay(500);
  ESP.restart();
}

void setupWeb() {
  server.on("/", handleRoot);
  server.on("/set", handleSet);
  server.on("/wifisave", handleWifiSave);
  server.on("/reboot", [] { server.send(200, "text/plain", "rebooting"); delay(300); ESP.restart(); });
  server.on("/v.json", [] {
    server.send(200, "text/plain", "{\"m\":\"SmallTV-Ultra\",\"v\":\"" FW_VERSION "\"}");
  });
  server.on("/safemode", [] {   // test hook / manual entry: pretend 3 boots failed, then restart
    writeBoot(SAFE_AFTER);
    server.send(200, "text/plain", "Restarting into safe mode");
    delay(300);
    ESP.restart();
  });
  server.on("/flash.bin", HTTP_GET, handleFlashBin);
  server.on("/flash.md5", HTTP_GET, handleFlashMd5);
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.begin();
}

// -------------------------------------------------------------------- setup ---

void bootMsg(const String &a, const String &b = "") {
  tft.fillRect(0, 100, 240, 60, C_BG);
  text(a, 120, 110, TC_DATUM, C_TEXT, 0);
  if (b.length()) text(b, 120, 132, TC_DATUM, C_MUTED, 0);
}

void setup() {
  Serial.begin(115200);
  bootGuard();
  readCrash();
  pinMode(BL_PIN, OUTPUT);
  digitalWrite(BL_PIN, HIGH);   // backlight off during init (active low); don't touch `brightness`
  sigmaDeltaEnable();
  sigmaDeltaSetPrescaler(BL_SD_PRESCALER);

  tft.init();
  tft.setRotation(0);
  setPalette(false);
  tft.fillScreen(C_BG);
  if (!safeMode) loadSettings();   // safe mode doesn't touch the filesystem
  setBacklight(safeMode ? 40 : brightness);

  int dw = tft.textWidth("88", 7);
  digitW = dw / 2;
  clockX = 10;
  colonX = clockX + dw + 5;
  mmX = colonX + 5 + 6;

  text(safeMode ? "Safe mode" : "SmallTV live", 120, 70, TC_DATUM, safeMode ? C_CRIT : C_WORK, 0, 4);
  bootMsg("Connecting to Wi-Fi...", WiFi.SSID());

  WiFi.persistent(false);   // don't rewrite saved credentials on every boot
  WiFi.mode(WIFI_STA);
  WiFi.hostname(HOSTNAME);
  WiFi.begin();             // credentials already saved in the SDK
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(100);

  if (WiFi.status() == WL_CONNECTED) {
    bootMsg(WiFi.localIP().toString(), "http://" HOSTNAME ".local");
    MDNS.begin(HOSTNAME);
    MDNS.addService("http", "tcp", 80);
  } else {
    apMode = true;
    WiFi.mode(WIFI_AP);
    WiFi.softAP("SmallTV-Setup");
    bootMsg("Wi-Fi failed. Join hotspot", "SmallTV-Setup -> 192.168.4.1");
  }
  setupWeb();
  if (safeMode) {
    writeBoot(0);   // a reboot from safe mode tries the normal firmware again
    tft.fillScreen(C_BG);
    text("Safe mode", 120, 40, TC_DATUM, C_CRIT, 0, 4);
    text("Firmware failed to start", 120, 84, TC_DATUM, C_TEXT, 0);
    text("3 times in a row.", 120, 102, TC_DATUM, C_TEXT, 0);
    text(apMode ? "Join Wi-Fi: SmallTV-Setup" : "Update or reboot at:", 120, 140, TC_DATUM, C_MUTED, 0);
    text(apMode ? "http://192.168.4.1" : "http://" + WiFi.localIP().toString(), 120, 160, TC_DATUM, C_TEXT, 0);
    return;
  }
  udp.begin(UDP_PORT);
  delay(1500);

  tft.fillScreen(C_BG);
  if (apMode) {
    text("Setup mode", 120, 80, TC_DATUM, C_CRIT, 0, 4);
    text("Join Wi-Fi: SmallTV-Setup", 120, 120, TC_DATUM, C_TEXT, 0);
    text("then open 192.168.4.1", 120, 142, TC_DATUM, C_MUTED, 0);
  } else {
    drawWaitingBody();
  }
}

// --------------------------------------------------------------------- loop ---

void loop() {
  server.handleClient();
  checkHealthy();
  uint32_t fh = ESP.getFreeHeap();
  if (fh < minHeap) minHeap = fh;
  // Safe mode retries the normal firmware after 10 min, but only with Wi-Fi (without it, safe
  // mode is how the network gets set up) and never during an upload. writeBoot(0) in setup()
  // makes the restart count as a fresh try; 3 quick failures bring it back here.
  if (safeMode && !apMode && millis() > SAFE_RETRY_MS && !Update.isRunning()) ESP.restart();
  if (apMode) return;
  MDNS.update();
  if (safeMode) return;

  bool got = false;
  while (int len = udp.parsePacket()) {
    char buf[256];
    int n = udp.read(buf, sizeof(buf) - 1);
    buf[max(0, n)] = 0;
    (void)len;
    parsePacket(buf);
    got = true;
  }

  uint32_t now = millis();
  serviceSave(now);

  bool red = nightRed && isNight();        // switch palette at the night boundaries
  if (red != redPalette) {
    setPalette(red);
    if (!screenIsOff && !cleaning()) redrawAll();
  }

  bool off = wantScreenOff();              // Mac locked or no data: black panel, backlight off
  if (off != screenIsOff) {
    screenIsOff = off;
    if (off) {
      cleanUntilMs = 0;
      applyBacklight(0);
      tft.fillScreen(TFT_BLACK);
    } else {
      redrawAll();                         // draw first, then light it
    }
    updateBacklight();
  }
  if (screenIsOff) return;

  if (cleanUntilMs) {                      // clean mode owns the screen
    if (cleaning()) {
      if (lastCleanStepMs == 0 || now - lastCleanStepMs >= CLEAN_STEP_MS) { lastCleanStepMs = now; cleanStep(); }
      updateBacklight();
      return;
    }
    cleanUntilMs = 0;                      // finished: back to the dashboard
    redrawAll();
  }

  if (now - lastShiftMs >= SHIFT_MS) { lastShiftMs = now; nextShift(); }
  if (wipeEvery && haveData) {
    uint32_t t = nowEpoch();                 // Mac local time
    long slot = t / 60;
    if (slot % wipeEvery == 0 && t % 60 < 5 && slot != lastWipeSlot) {
      lastWipeSlot = slot;
      cleanUntilMs = now + wipeSec * 1000UL;
      cleanIdx = 0;
      lastCleanStepMs = 0;
      return;
    }
  }
  updateBacklight();

  bool stale = !fresh();
  if (haveData && (got || stale != wasStale)) {
    drawBody();
    wasStale = stale;
  }
  animateStripe(now);
  if (now - lastClockMs >= 500) {
    lastClockMs = now;
    drawClock();
  }
}
