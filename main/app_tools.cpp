#include <string.h>
#include <stdio.h>
#include <time.h>
#include <SD.h>
#include <Preferences.h>
#include "app_tools.h"
#include "hfp_audio.h"
#include "app_phone.h"
#include "gps_nmea.h"
#include "time_sync.h"
#include "sd_storage.h"
#include "sys_ctrl.h"
#include "keypad_165.h"

// =====================================================================
//  1. OFFLINE VOICE MEMOS (/memos/MEMO_NNN.wav)
// =====================================================================
static char     s_memos[16][24];
static uint8_t  s_memoN = 0;
static uint8_t  s_memoSel = 0;
static uint32_t s_memoLastDraw = 0;

static void scanMemos() {
  s_memoN = 0;
  if (!sd_ready() || !SD.exists("/memos")) return;
  File dir = SD.open("/memos");
  if (!dir) return;
  while (s_memoN < 16) {
    File f = dir.openNextFile();
    if (!f) break;
    if (!f.isDirectory()) {
      const char* nm = f.name();
      const char* slash = strrchr(nm, '/');
      const char* base = slash ? slash + 1 : nm;
      const size_t l = strlen(base);
      if (l > 4 && strcasecmp(base + l - 4, ".wav") == 0) {
        ui_copy(s_memos[s_memoN++], sizeof(s_memos[0]), base);
      }
    }
    f.close();
  }
  dir.close();
  if (s_memoSel >= s_memoN && s_memoN > 0) s_memoSel = (uint8_t)(s_memoN - 1);
}

static void nextMemoPath(char* out, size_t cap) {
  if (!sd_ready()) { out[0] = '\0'; return; }
  for (uint16_t i = 1; i <= 999; i++) {
    snprintf(out, cap, "/memos/MEMO_%03u.wav", (unsigned)i);
    if (!SD.exists(out)) return;
  }
  snprintf(out, cap, "/memos/MEMO_999.wav");
}

void memos_enter() {
  s_memoSel = 0;
  scanMemos();
}

void memos_leave() {
  if (hfp_memo_is_rec())  hfp_memo_stop_rec();
  if (hfp_memo_is_play()) hfp_memo_stop_play();
}

bool memos_tick(uint32_t now) {
  if ((hfp_memo_is_rec() || hfp_memo_is_play()) && (uint32_t)(now - s_memoLastDraw) >= 250UL) {
    s_memoLastDraw = now;
    return true;
  }
  return false;
}

bool memos_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  (void)jpr; (void)lp; (void)now;
  if (hfp_memo_is_rec()) {
    if (jp & (KEY_SELECT | KEY_ACTION | KEY_BACK)) {
      hfp_memo_stop_rec();
      const uint32_t t0 = millis();
      while (hfp_memo_is_rec() && (uint32_t)(millis() - t0) < 300UL) delay(5);
      scanMemos();
      ui_toast("Memo saved", Theme::OK, 1400);
      return true;
    }
    return false;
  }
  if (hfp_memo_is_play()) {
    if (jp & KEY_AUX1) {
      const AudioOutput cur = hfp_state().output;
      hfp_set_output(cur == AUDIO_OUT_SPEAKER ? AUDIO_OUT_EARPIECE : AUDIO_OUT_SPEAKER);
      return true;
    }
    if (jp & (KEY_SELECT | KEY_BACK)) {
      hfp_memo_stop_play();
      return true;
    }
    return false;
  }

  if (jp & KEY_BACK) { nav.target = NAV_HOME; return true; }
  if (jp & KEY_ACTION) {
    if (!sd_ready()) { ui_toast("Insert SD card", Theme::ERR, 1600); return true; }
    char path[40];
    nextMemoPath(path, sizeof(path));
    if (!hfp_memo_start_rec(path)) ui_toast("Busy / cannot record", Theme::WARN, 1500);
    return true;
  }
  if ((jp & KEY_UP) && s_memoSel > 0) { s_memoSel--; return true; }
  if ((jp & KEY_DOWN) && s_memoSel + 1 < s_memoN) { s_memoSel++; return true; }
  if (jp & KEY_SELECT) {
    if (s_memoN == 0) {
      if (!sd_ready()) { ui_toast("Insert SD card", Theme::ERR, 1600); return true; }
      char path[40]; nextMemoPath(path, sizeof(path));
      hfp_memo_start_rec(path);
      return true;
    }
    char path[48];
    snprintf(path, sizeof(path), "/memos/%s", s_memos[s_memoSel]);
    hfp_set_output(AUDIO_OUT_SPEAKER);
    hfp_memo_start_play(path);
    return true;
  }
  if ((jp & KEY_MENU) && s_memoN > 0) {
    if (!sd_ready()) { ui_toast("Insert SD card", Theme::ERR, 1600); return true; }
    char path[48];
    snprintf(path, sizeof(path), "/memos/%s", s_memos[s_memoSel]);
    SD.remove(path);
    scanMemos();
    ui_toast("Memo deleted", Theme::WARN, 1200);
    return true;
  }
  return false;
}

void memos_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  ui_statusBar(c, nullptr);
  const bool rec  = hfp_memo_is_rec();
  const bool play = hfp_memo_is_play();
  ui_header(c, "Voice Memos", rec ? "REC" : (play ? "PLAY" : (sd_ready() ? "SD" : "No SD")));

  if (rec || play) {
    const uint32_t sec = hfp_memo_elapsed_sec();
    char tm[16];
    snprintf(tm, sizeof(tm), "%02lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
    ui_pill(c, 56, 60, 128, 28, rec ? "RECORDING" : "PLAYING", rec ? Theme::ERR : Theme::OK, 0xFFFF);
    ui_labelCentered(c, TFT_W / 2, 108, Theme::TEXT, tm, true);
    if (rec) {
      // Live 3-bar mic meter
      const uint8_t lv = hfp_state().mic_level;
      for (uint8_t b = 0; b < 3; b++) {
        c.fillRect((int16_t)(98 + b * 18), 140, 12, 14, (b < lv) ? Theme::OK : Theme::BORDER);
      }
      ui_textCentered(c, TFT_W / 2, 166, 1, Theme::TEXT_DIM, "8 kHz WAV -> /memos/");
      ui_softkeys(c, "", "Stop & Save", "Stop");
    } else {
      ui_textCentered(c, TFT_W / 2, 146, 1, Theme::TEXT_DIM, hfp_state().output == AUDIO_OUT_SPEAKER ? "Output: Speaker (AUX1)" : "Output: Earpiece (AUX1)");
      ui_softkeys(c, "AUX1 Out", "Stop", "Stop");
    }
    return;
  }

  if (s_memoN == 0) {
    ui_labelCentered(c, TFT_W / 2, 98, Theme::TEXT_DIM, "No voice memos");
    ui_textCentered(c, TFT_W / 2, 122, 1, Theme::TEXT_DIM, "Press ACTION or OK to record");
  } else {
    const uint8_t top = (s_memoSel >= 5) ? (uint8_t)(s_memoSel - 4) : 0;
    for (uint8_t i = 0; i < 5 && (top + i) < s_memoN; i++) {
      const uint8_t idx = (uint8_t)(top + i);
      ui_rowAt(c, (int16_t)(UI_LIST_Y + i * UI_ROW_H), s_memos[idx], "WAV", idx == s_memoSel, Theme::TEXT_DIM, false);
    }
  }
  ui_softkeys(c, s_memoN ? "Delete" : "", s_memoN ? "Play" : "Record", "Back");
}

// =====================================================================
//  2. ALARMS & COUNTDOWN TIMER (SCR_TOOLS)
// =====================================================================
static bool     s_alarmOn = false;
static uint8_t  s_alarmH = 6;
static uint8_t  s_alarmM = 30;
static int16_t  s_alarmLastMin = -1;
static uint32_t s_snoozeUntilMs = 0;

static uint32_t s_timerSetSec = 300;   // default 5 min
static uint32_t s_timerRemSec = 300;
static bool     s_timerRun = false;
static uint32_t s_timerLastTickMs = 0;

static uint8_t  s_alertKind = 0;       // 0=none, 1=alarm, 2=timer
static uint8_t  s_toolTab = 0;         // 0=Alarm, 1=Timer
static uint8_t  s_toolField = 0;       // Alarm: 0=Toggle,1=Hr,2=Min | Timer: 0=Start,1=Min,2=Reset
static uint32_t s_toolLastDraw = 0;

static void saveAlarmNvs() {
  Preferences p;
  if (p.begin("baseos_alm", false)) {
    p.putBool("on", s_alarmOn);
    p.putUChar("h", s_alarmH);
    p.putUChar("m", s_alarmM);
    p.end();
  }
}

void tools_init() {
  Preferences p;
  if (p.begin("baseos_alm", true)) {
    s_alarmOn = p.getBool("on", false);
    s_alarmH  = p.getUChar("h", 6);
    s_alarmM  = p.getUChar("m", 30);
    p.end();
  }
  if (s_alarmH > 23) s_alarmH = 6;
  if (s_alarmM > 59) s_alarmM = 30;
}

bool tools_alertActive() { return s_alertKind != 0; }

bool tools_bgTick(uint32_t now) {
  bool fired = false;

  // 1. Check snoozed alarm
  if (s_snoozeUntilMs && (int32_t)(now - s_snoozeUntilMs) >= 0) {
    s_snoozeUntilMs = 0;
    s_alertKind = 1;
    hfp_set_alarm_tone(true);
    fired = true;
  }

  // 2. Check daily IST alarm
  if (s_alarmOn && time_isValid() && s_alertKind == 0) {
    time_t t = time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    const int16_t curMin = (int16_t)(tmv.tm_hour * 60 + tmv.tm_min);
    if (tmv.tm_hour == s_alarmH && tmv.tm_min == s_alarmM && curMin != s_alarmLastMin) {
      s_alarmLastMin = curMin;
      s_alertKind = 1;
      hfp_set_alarm_tone(true);
      fired = true;
    }
  }

  // 3. Tick countdown timer
  if (s_timerRun) {
    if ((uint32_t)(now - s_timerLastTickMs) >= 1000UL) {
      s_timerLastTickMs += 1000UL;
      if (s_timerRemSec > 0) s_timerRemSec--;
      if (s_timerRemSec == 0) {
        s_timerRun = false;
        s_alertKind = 2;
        hfp_set_alarm_tone(true);
        fired = true;
      }
    }
  }
  return fired;
}

void tools_enter() { s_toolField = 0; }
void tools_leave() {}

bool tools_tick(uint32_t now) {
  if ((s_timerRun || s_alertKind != 0) && (uint32_t)(now - s_toolLastDraw) >= 500UL) {
    s_toolLastDraw = now;
    return true;
  }
  return false;
}

bool tools_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  (void)lp;
  if (s_alertKind != 0) {
    if (jp & (KEY_SELECT | KEY_BACK | KEY_ACTION)) {
      s_alertKind = 0;
      s_snoozeUntilMs = 0;
      hfp_set_alarm_tone(false);
      return true;
    }
    if ((jp & KEY_MENU) && s_alertKind == 1) {
      s_alertKind = 0;
      hfp_set_alarm_tone(false);
      s_snoozeUntilMs = now + 5UL * 60UL * 1000UL;
      ui_toast("Snoozed 5 min", Theme::WARN, 1600);
      return true;
    }
    return false;
  }

  if (jp & KEY_BACK) { nav.target = NAV_HOME; return true; }
  if (jp & KEY_LEFT)  { s_toolTab = 0; s_toolField = 0; return true; }
  if (jp & KEY_RIGHT) { s_toolTab = 1; s_toolField = 0; return true; }
  if ((jp & KEY_UP) && s_toolField > 0)   { s_toolField--; return true; }
  if ((jp & KEY_DOWN) && s_toolField < 2) { s_toolField++; return true; }

  if (s_toolTab == 0) { // Alarm
    if (jp & KEY_SELECT) {
      if (s_toolField == 0) { s_alarmOn = !s_alarmOn; s_alarmLastMin = -1; saveAlarmNvs(); }
      else if (s_toolField == 1) { s_alarmH = (uint8_t)((s_alarmH + 1) % 24); saveAlarmNvs(); }
      else if (s_toolField == 2) { s_alarmM = (uint8_t)((s_alarmM + 5) % 60); saveAlarmNvs(); }
      return true;
    }
    if (jpr & KEY_ACTION) {
      if (s_toolField == 1) { s_alarmH = (uint8_t)((s_alarmH + 1) % 24); saveAlarmNvs(); return true; }
      if (s_toolField == 2) { s_alarmM = (uint8_t)((s_alarmM + 1) % 60); saveAlarmNvs(); return true; }
    }
  } else { // Timer
    if (jp & KEY_SELECT) {
      if (s_toolField == 0) {
        if (!s_timerRun && s_timerRemSec == 0) s_timerRemSec = s_timerSetSec;
        s_timerRun = !s_timerRun;
        s_timerLastTickMs = now;
      } else if (s_toolField == 1) {
        s_timerRun = false;
        s_timerSetSec = (s_timerSetSec >= 3600) ? 60 : (s_timerSetSec + 60);
        s_timerRemSec = s_timerSetSec;
      } else if (s_toolField == 2) {
        s_timerRun = false;
        s_timerRemSec = s_timerSetSec;
      }
      return true;
    }
    if (jp & KEY_MENU) {
      s_timerRun = false;
      s_timerSetSec = (s_timerSetSec == 60) ? 300 : ((s_timerSetSec == 300) ? 600 : ((s_timerSetSec == 600) ? 1500 : 60));
      s_timerRemSec = s_timerSetSec;
      return true;
    }
  }
  return false;
}

void tools_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  ui_statusBar(c, nullptr);

  if (s_alertKind != 0) {
    ui_header(c, s_alertKind == 1 ? "ALARM!" : "TIMER DONE!", "RING");
    ui_pill(c, 36, 76, 168, 44, s_alertKind == 1 ? "WAKE UP" : "TIME IS UP", Theme::WARN, 0xFFFF);
    ui_textCentered(c, TFT_W / 2, 144, 1, Theme::TEXT, "Press OK or BACK to stop");
    if (s_alertKind == 1) ui_textCentered(c, TFT_W / 2, 164, 1, Theme::TEXT_DIM, "MENU: Snooze 5 minutes");
    ui_softkeys(c, s_alertKind == 1 ? "Snooze" : "", "Stop", "Stop");
    return;
  }

  ui_header(c, "Alarms & Timer", s_toolTab == 0 ? (s_alarmOn ? "ON" : "OFF") : (s_timerRun ? "RUN" : "IDLE"));
  if (c.intersects(40, 24)) {
    if (s_toolTab == 0) {
      ui_pill(c, 8, 43, 108, 18, "Alarm", Theme::ACCENT, Theme::ON_ACCENT);
      ui_textCentered(c, 178, 48, 1, Theme::TEXT_DIM, "Timer");
    } else {
      ui_textCentered(c, 62, 48, 1, Theme::TEXT_DIM, "Alarm");
      ui_pill(c, 124, 43, 108, 18, "Timer", Theme::ACCENT, Theme::ON_ACCENT);
    }
  }

  if (s_toolTab == 0) {
    char tb[12];
    snprintf(tb, sizeof(tb), "%02u:%02u", (unsigned)s_alarmH, (unsigned)s_alarmM);
    ui_labelCentered(c, TFT_W / 2, 74, Theme::TEXT, tb, true);
    char hr[10], mn[10];
    snprintf(hr, sizeof(hr), "%02u", (unsigned)s_alarmH);
    snprintf(mn, sizeof(mn), "%02u", (unsigned)s_alarmM);
    ui_rowAt(c, 104, "Daily Alarm", s_alarmOn ? "ON" : "OFF", s_toolField == 0, s_alarmOn ? Theme::OK : Theme::TEXT_DIM, false);
    ui_rowAt(c, 136, "Hour (+1)",   hr, s_toolField == 1, Theme::TEXT_DIM, false);
    ui_rowAt(c, 168, "Minute (+5 / ACT +1)", mn, s_toolField == 2, Theme::TEXT_DIM, false);
    ui_softkeys(c, "", "Change", "Back");
  } else {
    char tb[16];
    snprintf(tb, sizeof(tb), "%02lu:%02lu", (unsigned long)(s_timerRemSec / 60), (unsigned long)(s_timerRemSec % 60));
    ui_labelCentered(c, TFT_W / 2, 74, Theme::TEXT, tb, true);
    char dur[14];
    snprintf(dur, sizeof(dur), "%lu min", (unsigned long)(s_timerSetSec / 60));
    ui_rowAt(c, 104, s_timerRun ? "Pause Timer" : "Start Timer", "", s_toolField == 0, s_timerRun ? Theme::WARN : Theme::OK, false);
    ui_rowAt(c, 136, "Add +1 min", dur, s_toolField == 1, Theme::TEXT_DIM, false);
    ui_rowAt(c, 168, "Reset Timer", "", s_toolField == 2, Theme::TEXT_DIM, false);
    ui_softkeys(c, "Preset", "Select", "Back");
  }
}

// =====================================================================
//  3. EMERGENCY SOS (SCR_SOS)
// =====================================================================
static bool     s_sosSiren = false;
static uint32_t s_sosLastDraw = 0;

void sos_enter() {
  s_sosSiren = false;
  hfp_set_sos_siren(false);
}

void sos_leave() {
  s_sosSiren = false;
  hfp_set_sos_siren(false);
}

bool sos_tick(uint32_t now) {
  if ((uint32_t)(now - s_sosLastDraw) >= 1000UL) {
    s_sosLastDraw = now;
    return true;
  }
  return false;
}

bool sos_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  (void)jpr; (void)lp; (void)now;
  if (jp & KEY_BACK) {
    sos_leave();
    nav.target = NAV_HOME;
    return true;
  }
  if (jp & KEY_MENU) {
    s_sosSiren = !s_sosSiren;
    hfp_set_sos_siren(s_sosSiren);
    return true;
  }
  if (jp & (KEY_SELECT | KEY_ACTION)) {
    sos_leave();
    if (!hfp_state().bt_connected) { ui_toast("BT Phone not connected", Theme::ERR, 2000); return true; }
    hfp_dial("112");
    nav.target = NAV_PHONE; nav.param = 2;
    return true;
  }
  if (jp & KEY_T9_2) {
    sos_leave();
    if (phone_trySpeedDial('2')) { nav.target = NAV_PHONE; nav.param = 2; }
    return true;
  }
  return false;
}

void sos_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  ui_statusBar(c, nullptr);
  ui_header(c, "EMERGENCY SOS", s_sosSiren ? "SIREN" : "112");

  const GpsData& g = gps_data();
  char latStr[28], lonStr[28], satStr[28];
  if (g.fixValid) {
    snprintf(latStr, sizeof(latStr), "Lat: %.5f", (double)g.latE7 / 1e7);
    snprintf(lonStr, sizeof(lonStr), "Lon: %.5f", (double)g.lonE7 / 1e7);
    snprintf(satStr, sizeof(satStr), "GPS Fix OK (%u sats)", (unsigned)g.sats);
  } else {
    ui_copy(latStr, sizeof(latStr), "Lat: Waiting for GPS...");
    ui_copy(lonStr, sizeof(lonStr), "Lon: Move to open sky");
    snprintf(satStr, sizeof(satStr), "Sats: %u", (unsigned)g.sats);
  }

  if (c.intersects(46, 62)) {
    c.fillRoundRect(8, 46, 224, 62, 8, Theme::SURFACE);
    c.drawRoundRect(8, 46, 224, 62, 8, Theme::ERR);
    ui_text(c, 16, 54, 1, Theme::TEXT, latStr);
    ui_text(c, 16, 70, 1, Theme::TEXT, lonStr);
    ui_text(c, 16, 88, 1, g.fixValid ? Theme::OK : Theme::WARN, satStr);
  }

  ui_pill(c, 16, 122, 208, 34, "OK / ACT : CALL 112", Theme::ERR, 0xFFFF);

  char ice[24] = "";
  const bool hasIce = phone_speedDialGet('2', ice, sizeof(ice));
  ui_textCentered(c, TFT_W / 2, 170, 1, Theme::TEXT, hasIce ? "Key 2 : Call Speed Dial #2" : "Key 2 : Set Speed Dial #2 for ICE");
  ui_textCentered(c, TFT_W / 2, 190, 1, s_sosSiren ? Theme::ERR : Theme::TEXT_DIM, s_sosSiren ? "MENU : Stop SOS Siren" : "MENU : Start Loud SOS Siren");

  ui_softkeys(c, s_sosSiren ? "Stop Siren" : "Siren", "Call 112", "Exit");
}
