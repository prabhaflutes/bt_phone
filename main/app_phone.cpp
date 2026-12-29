#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <SD.h>
#include <Preferences.h>
#include "app_phone.h"
#include "hfp_audio.h"
#include "keypad_165.h"
#include "wifi_manager.h"
#include "sys_ctrl.h"
#include "sd_storage.h"
#include "notify.h"

enum PhoneView : uint8_t {
  PV_HUB = 0,       // Recents | Keypad | BT Status
  PV_DIALER,        // Feature-phone Instant Dialer
  PV_INCOMING,      // Full-screen Incoming Call Alert
  PV_ACTIVE,        // Active / Outgoing Call (Earpiece/Speaker pill + 3-bar Mic Meter)
  PV_DTMF,          // In-Call DTMF Keypad
  PV_STATUS,        // BT Status, Pairing & Audio Tests
  PV_SPEEDDIAL      // Speed Dial 2-9 Manager
};

struct CallLogItem {
  char     number[24];
  char     name[24];
  uint8_t  dir;      // 0=incoming, 1=outgoing, 2=missed
  uint16_t durSec;
};

static PhoneView   s_view = PV_HUB;
static uint8_t     s_hubTab = 0; // 0=Recents, 1=Keypad, 2=BT
static uint8_t     s_sel = 0;
static char        s_dial[28] = "";
static char        s_dtmf[16] = "";
static char        s_callerName[28] = "";
static char        s_lastNumResolved[28] = "";
static uint8_t     s_callTile = 0; // 0=Spkr/Ear, 1=Mute, 2=Keys, 3=Hold
static CallState   s_prevState = CALL_IDLE;
static bool        s_callWasOutgoing = false;
static uint32_t    s_lastTickDraw = 0;
static bool        s_wifiPausedForCall = false;
static uint32_t    s_wifiResumeAt = 0;

static CallLogItem s_recents[12];
static uint8_t     s_recentN = 0;

static const char* kCallLogPath = "/baseos_calls.txt";
static const char* kContactsPath = "/contacts.vcf";

static void digitsOnly(const char* in, char* out, size_t cap) {
  size_t w = 0;
  if (in) {
    for (const char* p = in; *p && w + 1 < cap; p++) {
      if (isdigit((unsigned char)*p)) out[w++] = *p;
    }
  }
  out[w] = '\0';
}

static bool numbersMatch(const char* a, const char* b) {
  char da[24], db[24];
  digitsOnly(a, da, sizeof(da));
  digitsOnly(b, db, sizeof(db));
  const size_t la = strlen(da), lb = strlen(db);
  if (la < 6 || lb < 6) return (la > 0 && strcmp(da, db) == 0);
  const size_t n = (la < lb ? la : lb);
  const size_t cmpLen = (n > 10) ? 10 : n;
  return strcmp(da + la - cmpLen, db + lb - cmpLen) == 0;
}

static void lookupContactName(const char* num, char* out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  if (!num || !num[0] || !sd_ready() || !SD.exists(kContactsPath)) return;
  File f = SD.open(kContactsPath, FILE_READ);
  if (!f) return;

  char line[128];
  char curFn[28] = "";
  while (f.available()) {
    const size_t n = f.readBytesUntil('\n', line, sizeof(line) - 1);
    line[n] = '\0';
    // strip CR
    if (n > 0 && line[n - 1] == '\r') line[n - 1] = '\0';
    if (strncasecmp(line, "BEGIN:VCARD", 11) == 0) {
      curFn[0] = '\0';
    } else if (strncasecmp(line, "FN:", 3) == 0) {
      ui_copy(curFn, sizeof(curFn), line + 3);
    } else if (strncasecmp(line, "TEL", 3) == 0) {
      const char* colon = strchr(line, ':');
      if (colon && curFn[0] && numbersMatch(num, colon + 1)) {
        ui_copy(out, cap, curFn);
        break;
      }
    }
  }
  f.close();
}

static const char* resolveCallerDisplay(const char* num) {
  if (!num || !num[0]) return "Unknown";
  if (strcmp(num, s_lastNumResolved) != 0) {
    ui_copy(s_lastNumResolved, sizeof(s_lastNumResolved), num);
    lookupContactName(num, s_callerName, sizeof(s_callerName));
  }
  return s_callerName[0] ? s_callerName : num;
}

static void saveRecentsToSd() {
  if (!sd_ready()) return;
  File f = SD.open(kCallLogPath, FILE_WRITE);
  if (!f) return;
  char line[80];
  for (uint8_t i = 0; i < s_recentN; i++) {
    snprintf(line, sizeof(line), "%u|%u|%s|%s\n",
             (unsigned)s_recents[i].dir, (unsigned)s_recents[i].durSec,
             s_recents[i].number, s_recents[i].name);
    f.print(line);
  }
  f.close();
}

static void loadRecentsFromSd() {
  s_recentN = 0;
  if (!sd_ready() || !SD.exists(kCallLogPath)) return;
  File f = SD.open(kCallLogPath, FILE_READ);
  if (!f) return;
  char line[80];
  while (f.available() && s_recentN < 12) {
    const size_t n = f.readBytesUntil('\n', line, sizeof(line) - 1);
    line[n] = '\0';
    if (n > 0 && line[n - 1] == '\r') line[n - 1] = '\0';
    char* p1 = strchr(line, '|');
    if (!p1) continue;
    *p1++ = '\0';
    char* p2 = strchr(p1, '|');
    if (!p2) continue;
    *p2++ = '\0';
    char* p3 = strchr(p2, '|');
    if (!p3) continue;
    *p3++ = '\0';
    s_recents[s_recentN].dir = (uint8_t)atoi(line);
    s_recents[s_recentN].durSec = (uint16_t)atoi(p1);
    ui_copy(s_recents[s_recentN].number, sizeof(s_recents[s_recentN].number), p2);
    ui_copy(s_recents[s_recentN].name, sizeof(s_recents[s_recentN].name), p3);
    s_recentN++;
  }
  f.close();
}

static void pushRecent(const char* num, uint8_t dir, uint16_t durSec) {
  if (!num || !num[0]) return;
  const uint8_t move = (s_recentN < 12) ? s_recentN : 11;
  for (int i = move; i > 0; i--) s_recents[i] = s_recents[i - 1];
  ui_copy(s_recents[0].number, sizeof(s_recents[0].number), num);
  lookupContactName(num, s_recents[0].name, sizeof(s_recents[0].name));
  s_recents[0].dir = dir;
  s_recents[0].durSec = durSec;
  if (s_recentN < 12) s_recentN++;
  saveRecentsToSd();
}


static char s_speedDial[8][24];
static bool s_sdLoaded = false;

static void loadSpeedDialCache() {
  memset(s_speedDial, 0, sizeof(s_speedDial));
  Preferences p;
  if (p.begin("baseos_sd", true)) {
    for (uint8_t i = 0; i < 8; i++) {
      char k[4] = {'k', (char)('2' + i), '\0', '\0'};
      p.getString(k, s_speedDial[i], sizeof(s_speedDial[i]));
      s_speedDial[i][sizeof(s_speedDial[i]) - 1] = '\0';
    }
    p.end();
  }
  s_sdLoaded = true;
}

bool phone_speedDialGet(char keyDigit, char* out, size_t cap) {
  if (!out || cap == 0) return false;
  out[0] = '\0';
  if (keyDigit < '2' || keyDigit > '9') return false;
  if (!s_sdLoaded) loadSpeedDialCache();
  const char* s = s_speedDial[keyDigit - '2'];
  if (!s[0]) return false;
  ui_copy(out, cap, s);
  return true;
}

void phone_speedDialSet(char keyDigit, const char* number) {
  if (keyDigit < '2' || keyDigit > '9') return;
  const uint8_t idx = (uint8_t)(keyDigit - '2');
  ui_copy(s_speedDial[idx], sizeof(s_speedDial[idx]), (number && number[0]) ? number : "");
  s_sdLoaded = true;
  Preferences p;
  if (p.begin("baseos_sd", false)) {
    char k[4] = {'k', keyDigit, '\0', '\0'};
    if (s_speedDial[idx][0]) p.putString(k, s_speedDial[idx]);
    else p.remove(k);
    p.end();
  }
}

bool phone_trySpeedDial(char keyDigit) {
  char num[24] = "";
  if (!phone_speedDialGet(keyDigit, num, sizeof(num))) {
    char msg[32];
    snprintf(msg, sizeof(msg), "Speed Dial %c empty", keyDigit);
    ui_toast(msg, Theme::WARN, 1500);
    return false;
  }
  if (!hfp_state().bt_connected) {
    ui_toast("Connect phone in BT settings", Theme::WARN, 1800);
    return false;
  }
  s_callWasOutgoing = true;
  hfp_dial(num);
  return true;
}

static char longPressSpeedDigit(uint32_t lp) {
  if (lp & KEY_T9_2) return '2';
  if (lp & KEY_T9_3) return '3';
  if (lp & KEY_T9_4) return '4';
  if (lp & KEY_T9_5) return '5';
  if (lp & KEY_T9_6) return '6';
  if (lp & KEY_T9_7) return '7';
  if (lp & KEY_T9_8) return '8';
  if (lp & KEY_T9_9) return '9';
  return 0;
}

void phone_init() {
  hfp_init();
  s_prevState = CALL_IDLE;
  s_callWasOutgoing = false;
  s_dial[0] = '\0';
  s_dtmf[0] = '\0';
  s_callerName[0] = '\0';
  s_lastNumResolved[0] = '\0';
  loadSpeedDialCache();
  loadRecentsFromSd();
}

void phone_enter(uint8_t mode, char initialDigit) {
  const HfpState& st = hfp_state();
  if (st.call_state == CALL_INCOMING) { s_view = PV_INCOMING; return; }
  if (st.call_state == CALL_ACTIVE || st.call_state == CALL_OUTGOING) { s_view = PV_ACTIVE; return; }
  if (mode == 1) {
    s_view = PV_DIALER;
    if (initialDigit) { s_dial[0] = initialDigit; s_dial[1] = '\0'; }
    else s_dial[0] = '\0';
  } else if (mode == 3) {
    s_view = PV_STATUS; s_sel = 0;
  } else {
    s_view = PV_HUB; s_hubTab = 0; s_sel = 0;
  }
}

void phone_leave() {
  hfp_set_loopback(false);
}

bool phone_callActiveOrRinging() {
  return hfp_state().call_state != CALL_IDLE;
}

bool phone_isIncomingRinging() {
  return hfp_state().call_state == CALL_INCOMING;
}

bool phone_handleLockedKeys(uint32_t jp) {
  if (hfp_state().call_state != CALL_INCOMING) return false;
  if (jp & (KEY_ACTION | KEY_SELECT)) { hfp_answer(); return true; }
  if (jp & KEY_BACK)                  { hfp_hangup(); return true; }
  return false;
}

bool phone_bgTick(uint32_t now) {
  const HfpState& st = hfp_state();
  hfp_set_silent(sys_prefs().mute);
  bool incomingJustStarted = false;

  if (st.call_state != s_prevState) {
    if (st.call_state == CALL_OUTGOING) {
      s_callWasOutgoing = true;
    } else if (st.call_state == CALL_INCOMING) {
      s_callWasOutgoing = false;
    }

    // Log completed / missed calls once when returning to IDLE
    if (st.call_state == CALL_IDLE) {
      const char* num = st.caller_num[0] ? st.caller_num : "Unknown";
      if (s_prevState == CALL_ACTIVE) {
        const int32_t dms = (int32_t)(now - st.call_start_ms);
        const uint16_t dur = (dms > 0) ? (uint16_t)((uint32_t)dms / 1000UL) : 0;
        pushRecent(num, s_callWasOutgoing ? 1 : 0, dur);
      } else if (s_prevState == CALL_OUTGOING) {
        pushRecent(num, 1, 0);
      } else if (s_prevState == CALL_INCOMING) {
        pushRecent(num, 2, 0);
        notify_push("Missed call", resolveCallerDisplay(num), NL_WARN, NAV_PHONE);
      }
      s_callWasOutgoing = false;
    }

    // Suspend Wi-Fi during active/ringing calls without overwriting NVS wifi_on!
    if (st.call_state != CALL_IDLE && wifi_enabled() && !wifi_suspended()) {
      s_wifiPausedForCall = true;
      s_wifiResumeAt = 0;
      wifi_setSuspended(true);
    } else if (st.call_state == CALL_IDLE && s_wifiPausedForCall) {
      s_wifiResumeAt = now + 3000UL;
    }

    if (st.call_state == CALL_INCOMING) {
      s_view = PV_INCOMING;
      incomingJustStarted = true;
    } else if (st.call_state == CALL_ACTIVE || st.call_state == CALL_OUTGOING) {
      s_view = PV_ACTIVE;
      s_dtmf[0] = '\0';
    } else if (s_view == PV_INCOMING || s_view == PV_ACTIVE || s_view == PV_DTMF) {
      s_view = PV_HUB;
    }
    s_prevState = st.call_state;
  }

  // Resume Wi-Fi 3 s after call ends if it was suspended automatically
  if (s_wifiPausedForCall && s_wifiResumeAt && (int32_t)(now - s_wifiResumeAt) >= 0) {
    s_wifiPausedForCall = false;
    s_wifiResumeAt = 0;
    wifi_setSuspended(false);
  }

  // Keep Status Bar Center updated with live green call timer pill when a call is active!
  if (st.call_state == CALL_ACTIVE) {
    const int32_t dms = (int32_t)(now - st.call_start_ms);
    const uint32_t sec = (dms > 0) ? ((uint32_t)dms / 1000UL) : 0;
    char tb[14];
    snprintf(tb, sizeof(tb), "CALL %02lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
    ui_setStatusCenter(tb, st.call_held ? Theme::WARN : Theme::OK);
  } else if (st.call_state == CALL_INCOMING) {
    ui_setStatusCenter("INCOMING", Theme::OK);
  } else if (st.call_state == CALL_OUTGOING) {
    ui_setStatusCenter("DIALING..", Theme::WARN);
  } else {
    ui_setStatusCenter("", 0);
  }
  return incomingJustStarted;
}

bool phone_tick(uint32_t now) {
  const HfpState& st = hfp_state();
  if ((st.call_state != CALL_IDLE || st.loopback_active) && (uint32_t)(now - s_lastTickDraw) >= 250UL) {
    s_lastTickDraw = now;
    return true;
  }
  return false;
}

bool phone_liveCardInfo(char* titleOut, size_t tCap, char* subOut, size_t sCap, char* idOut, size_t idCap) {
  const HfpState& st = hfp_state();
  if (st.call_state == CALL_IDLE) return false;
  ui_copy(titleOut, tCap, st.caller_num[0] ? resolveCallerDisplay(st.caller_num) : "Active call");
  if (st.call_state == CALL_ACTIVE) {
    const int32_t dms = (int32_t)(millis() - st.call_start_ms);
    const uint32_t sec = (dms > 0) ? ((uint32_t)dms / 1000UL) : 0;
    snprintf(subOut, sCap, "%s %02lu:%02lu  %s", st.call_held ? "Held" : "On call",
             (unsigned long)(sec / 60), (unsigned long)(sec % 60),
             st.output == AUDIO_OUT_SPEAKER ? "Speaker" : "Earpiece");
  } else if (st.call_state == CALL_INCOMING) {
    ui_copy(subOut, sCap, "Incoming call  Press OK");
  } else {
    ui_copy(subOut, sCap, "Dialing through phone...");
  }
  ui_copy(idOut, idCap, st.caller_num[0] ? st.caller_num : "call");
  return true;
}

static char keyToDigit(uint32_t jp, uint32_t lp) {
  if (lp & KEY_0)    return '+';
  if (jp & KEY_0)    return '0';
  if (jp & KEY_T9_1) return '1';
  if (jp & KEY_T9_2) return '2';
  if (jp & KEY_T9_3) return '3';
  if (jp & KEY_T9_4) return '4';
  if (jp & KEY_T9_5) return '5';
  if (jp & KEY_T9_6) return '6';
  if (jp & KEY_T9_7) return '7';
  if (jp & KEY_T9_8) return '8';
  if (jp & KEY_T9_9) return '9';
  if (jp & KEY_STAR) return '*';
  if (jp & KEY_HASH) return '#';
  return 0;
}

bool phone_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  (void)jpr; (void)now;
  const HfpState& st = hfp_state();
  const char d = keyToDigit(jp, lp);

  if (s_view == PV_INCOMING) {
    if (jp & (KEY_ACTION | KEY_SELECT)) { hfp_answer(); return true; }
    if (jp & KEY_BACK)                  { hfp_hangup(); return true; }
    return false;
  }

  if (s_view == PV_ACTIVE || s_view == PV_DTMF) {
    if (d) {
      hfp_send_dtmf(d);
      const size_t n = strlen(s_dtmf);
      if (n < sizeof(s_dtmf) - 1) { s_dtmf[n] = d; s_dtmf[n + 1] = '\0'; }
      s_view = PV_DTMF;
      return true;
    }
    if (jp & (KEY_UP | KEY_PTT_A))   { if (st.volume < 15) hfp_set_volume((uint8_t)(st.volume + 1)); return true; }
    if (jp & (KEY_DOWN | KEY_PTT_B)) { if (st.volume > 0)  hfp_set_volume((uint8_t)(st.volume - 1)); return true; }
    if (jp & KEY_AUX1) { hfp_set_output(st.output == AUDIO_OUT_EARPIECE ? AUDIO_OUT_SPEAKER : AUDIO_OUT_EARPIECE); return true; }
    if (s_view == PV_DTMF) {
      if (jp & KEY_BACK) { s_view = PV_ACTIVE; return true; }
      return false;
    }
    if ((jp & KEY_LEFT) && s_callTile > 0)  { s_callTile--; return true; }
    if ((jp & KEY_RIGHT) && s_callTile < 3) { s_callTile++; return true; }
    if (jp & KEY_SELECT) {
      if (s_callTile == 0) hfp_set_output(st.output == AUDIO_OUT_EARPIECE ? AUDIO_OUT_SPEAKER : AUDIO_OUT_EARPIECE);
      else if (s_callTile == 1) hfp_set_mute(!st.mic_muted);
      else if (s_callTile == 2) s_view = PV_DTMF;
      else if (s_callTile == 3) hfp_toggle_hold();
      return true;
    }
    if (jp & KEY_BACK) { hfp_hangup(); return true; }
    return false;
  }

  if (s_view == PV_SPEEDDIAL) {
    if (jp & KEY_BACK) { s_view = PV_DIALER; return true; }
    if ((jp & KEY_UP) && s_sel > 0)   { s_sel--; return true; }
    if ((jp & KEY_DOWN) && s_sel < 7) { s_sel++; return true; }
    const char slot = (char)('2' + s_sel);
    if (jp & KEY_SELECT) {
      if (s_dial[0]) {
        phone_speedDialSet(slot, s_dial);
        char m[32]; snprintf(m, sizeof(m), "Saved to key %c", slot);
        ui_toast(m, Theme::OK, 1600);
      } else {
        phone_trySpeedDial(slot);
      }
      return true;
    }
    if (jp & KEY_ACTION) { phone_trySpeedDial(slot); return true; }
    if (jp & KEY_MENU) {
      phone_speedDialSet(slot, "");
      char m[32]; snprintf(m, sizeof(m), "Cleared key %c", slot);
      ui_toast(m, Theme::WARN, 1400);
      return true;
    }
    return false;
  }

  if (s_view == PV_STATUS) {
    if (jp & KEY_BACK) { hfp_set_loopback(false); s_view = PV_HUB; return true; }
    if ((jp & KEY_UP) && s_sel > 0)   { s_sel--; return true; }
    if ((jp & KEY_DOWN) && s_sel < 4) { s_sel++; return true; }
    if (jp & (KEY_SELECT | KEY_ACTION)) {
      if (s_sel == 0) { hfp_start_pairing(); ui_toast("Discoverable: BaseOS Handset", Theme::ACCENT, 2200); }
      else if (s_sel == 1) { s_sel = 0; s_view = PV_SPEEDDIAL; }
      else if (s_sel == 2) { hfp_play_test_tone(AUDIO_OUT_EARPIECE); ui_toast("Earpiece tone", Theme::OK, 1200); }
      else if (s_sel == 3) { hfp_play_test_tone(AUDIO_OUT_SPEAKER);  ui_toast("Speaker tone", Theme::WARN, 1200); }
      else if (s_sel == 4) { hfp_set_loopback(!st.loopback_active); }
      return true;
    }
    return false;
  }

  if (s_view == PV_DIALER) {
    const char sdKey = longPressSpeedDigit(lp);
    if (sdKey && strlen(s_dial) <= 1) {
      s_dial[0] = '\0';
      phone_trySpeedDial(sdKey);
      return true;
    }
    if (d) {
      const size_t n = strlen(s_dial);
      if (n < sizeof(s_dial) - 1) { s_dial[n] = d; s_dial[n + 1] = '\0'; }
      return true;
    }
    if (lp & KEY_BACK) { s_dial[0] = '\0'; return true; }
    if (jp & KEY_BACK) {
      const size_t n = strlen(s_dial);
      if (n > 0) { s_dial[n - 1] = '\0'; return true; }
      nav.target = NAV_HOME; return true;
    }
    if (jp & (KEY_ACTION | KEY_SELECT)) {
      if (!st.bt_connected) { ui_toast("Connect phone in BT settings", Theme::WARN, 2000); return true; }
      s_callWasOutgoing = true;
      if (s_dial[0]) hfp_dial(s_dial);
      else hfp_redial();
      return true;
    }
    if (jp & KEY_MENU) { s_sel = 0; s_view = s_dial[0] ? PV_SPEEDDIAL : PV_STATUS; return true; }
    return false;
  }

  // PV_HUB (Recents | Keypad | BT)
  if (d) { s_dial[0] = d; s_dial[1] = '\0'; s_view = PV_DIALER; return true; }
  if (jp & KEY_BACK) { nav.target = NAV_HOME; return true; }
  if (jp & KEY_LEFT)  { s_hubTab = (uint8_t)((s_hubTab + 2) % 3); s_sel = 0; if (s_hubTab == 1) s_view = PV_DIALER; if (s_hubTab == 2) s_view = PV_STATUS; return true; }
  if (jp & KEY_RIGHT) { s_hubTab = (uint8_t)((s_hubTab + 1) % 3); s_sel = 0; if (s_hubTab == 1) s_view = PV_DIALER; if (s_hubTab == 2) s_view = PV_STATUS; return true; }
  if ((jp & KEY_UP) && s_sel > 0) { s_sel--; return true; }
  if ((jp & KEY_DOWN) && s_sel + 1 < s_recentN) { s_sel++; return true; }
  if (jp & KEY_MENU) { s_sel = 0; s_view = PV_STATUS; return true; }
  if (jp & (KEY_ACTION | KEY_SELECT)) {
    if (!st.bt_connected) { ui_toast("Pair phone via MENU -> BT", Theme::WARN, 2000); return true; }
    s_callWasOutgoing = true;
    if (s_recentN > 0 && s_sel < s_recentN) hfp_dial(s_recents[s_sel].number);
    else hfp_redial();
    return true;
  }
  return false;
}

void phone_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  ui_statusBar(c, nullptr);
  const HfpState& st = hfp_state();

  if (s_view == PV_INCOMING) {
    ui_header(c, "Incoming call", sys_prefs().mute ? "SILENT" : "RING");
    if (c.intersects(48, 44)) {
      c.fillRoundRect(100, 48, 40, 40, 10, ui_avatarColor(st.caller_num));
      ui_drawGlyph24(c, UI_ICON_PHONE, 108, 56, 0xFFFF);
    }
    const char* disp = st.caller_num[0] ? resolveCallerDisplay(st.caller_num) : "Unknown caller";
    ui_labelCentered(c, TFT_W / 2, 100, Theme::TEXT, disp, true);
    if (s_callerName[0] && st.caller_num[0]) {
      ui_textCentered(c, TFT_W / 2, 122, 1, Theme::TEXT_DIM, st.caller_num);
    } else {
      ui_textCentered(c, TFT_W / 2, 126, 1, Theme::OK, sys_prefs().mute ? "Ringing (Silent)" : "Ringing (Speaker)");
    }
    ui_pill(c, 8, 174, 108, 38, "Answer", Theme::OK, 0xFFFF);
    ui_pill(c, 124, 174, 108, 38, "Decline", Theme::ERR, 0xFFFF);
    ui_softkeys(c, "", "Answer", "Decline");
    return;
  }

  if (s_view == PV_ACTIVE || s_view == PV_DTMF) {
    ui_header(c, st.call_state == CALL_OUTGOING ? "Dialing..." : (st.call_held ? "On hold" : "On call"), st.wideband_msbc ? "HD 16k" : "8k");
    if (c.intersects(44, 40)) {
      c.fillRoundRect(8, 44, 36, 36, 8, ui_avatarColor(st.caller_num));
      ui_drawGlyph24(c, UI_ICON_PHONE, 14, 50, 0xFFFF);
      const char* disp = st.caller_num[0] ? resolveCallerDisplay(st.caller_num) : "Active call";
      ui_label(c, 52, 52, Theme::TEXT, disp, true);
    }
    // Live timer + Earpiece/Speaker pill
    char tm[14] = "Calling..";
    if (st.call_state == CALL_ACTIVE) {
      const int32_t dms = (int32_t)(millis() - st.call_start_ms);
      const uint32_t sec = (dms > 0) ? ((uint32_t)dms / 1000UL) : 0;
      snprintf(tm, sizeof(tm), "%02lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
    }
    ui_label(c, 10, 94, Theme::TEXT, tm, true);
    const uint16_t rcol = (st.output == AUDIO_OUT_EARPIECE) ? Theme::OK :
                          ((st.output == AUDIO_OUT_SPEAKER) ? Theme::WARN : Theme::TEXT_DIM);
    ui_pill(c, 128, 92, 104, 22, st.output == AUDIO_OUT_EARPIECE ? "EARPIECE" :
            (st.output == AUDIO_OUT_SPEAKER ? "SPEAKER" : "PHONE"), rcol, 0xFFFF);

    if (s_view == PV_DTMF) {
      if (c.intersects(128, 48)) ui_focusRect(c, 8, 128, 224, 48, 8);
      ui_labelCentered(c, TFT_W / 2, 144, Theme::TEXT, s_dtmf[0] ? s_dtmf : "Press 0-9 * #", true);
      ui_softkeys(c, "", "", "Back");
      return;
    }

    // 4 Action Tiles + Live 3-bar Mic-Active Meter on Mute tile
    static const char* const kT[4] = {"Spkr", "Mute", "Keys", "Hold"};
    for (uint8_t i = 0; i < 4; i++) {
      const int16_t tx = (int16_t)(8 + i * 57);
      if (!c.intersects(124, 44)) continue;
      if (i == s_callTile) ui_focusRect(c, tx, 124, 53, 44, 8);
      else { c.fillRoundRect(tx, 124, 53, 44, 8, Theme::SURFACE); c.drawRoundRect(tx, 124, 53, 44, 8, Theme::BORDER); }
      const char* lb = (i == 0 && st.output == AUDIO_OUT_SPEAKER) ? "Ear" :
                       ((i == 1 && st.mic_muted) ? "Muted" :
                       ((i == 3 && st.call_held) ? "Held" : kT[i]));
      const uint16_t lcol = (i == 1 && st.mic_muted) ? Theme::ERR :
                            ((i == 3 && st.call_held) ? Theme::WARN : Theme::TEXT);
      ui_textCentered(c, (int16_t)(tx + 26), 146, 1, lcol, lb);
      if (i == 1 && !st.mic_muted) {
        for (uint8_t b = 0; b < 3; b++) {
          c.fillRect((int16_t)(tx + 17 + b * 7), 132, 4, 7, (b < st.mic_level) ? Theme::OK : Theme::BORDER);
        }
      }
    }
    // 15-segment +VGS volume bar
    if (c.intersects(174, 12)) {
      ui_text(c, 8, 176, 1, Theme::TEXT_DIM, "VOL");
      for (uint8_t i = 0; i < 15; i++) c.fillRect((int16_t)(34 + i * 12), 176, 9, 7, (i < st.volume) ? Theme::ACCENT : Theme::BORDER);
    }
    ui_pill(c, 60, 194, 120, 24, "End call", Theme::ERR, 0xFFFF);
    ui_softkeys(c, "AUX1 Spkr", "Select", "End");
    return;
  }

  if (s_view == PV_SPEEDDIAL) {
    ui_header(c, "Speed Dial", s_dial[0] ? "Save #" : "Hold 2-9");
    const uint8_t top = (s_sel >= 5) ? (uint8_t)(s_sel - 4) : 0;
    for (uint8_t i = 0; i < 5 && (top + i) < 8; i++) {
      const uint8_t idx = (uint8_t)(top + i);
      const char slot = (char)('2' + idx);
      char num[24] = "";
      char lbl[32];
      if (phone_speedDialGet(slot, num, sizeof(num))) {
        snprintf(lbl, sizeof(lbl), "[%c] %s", slot, resolveCallerDisplay(num));
      } else {
        snprintf(lbl, sizeof(lbl), "[%c] (Empty)", slot);
      }
      ui_rowAt(c, (int16_t)(UI_LIST_Y + i * UI_ROW_H), lbl, num[0] ? num : "", idx == s_sel, Theme::TEXT_DIM, false);
    }
    ui_softkeys(c, "Clear", s_dial[0] ? "Save" : "Call", "Back");
    return;
  }

  if (s_view == PV_STATUS) {
    ui_header(c, "BT Phone", st.bt_connected ? "Connected" : "Pair");
    if (c.intersects(44, 46)) {
      c.fillRoundRect(8, 44, 224, 46, 8, Theme::SURFACE);
      c.drawRoundRect(8, 44, 224, 46, 8, Theme::BORDER);
      ui_label(c, 16, 48, Theme::TEXT, st.bt_connected ? (st.phone_name[0] ? st.phone_name : "Paired Phone") : BT_DEVICE_NAME, true);
      char sub[40];
      if (st.pairing_mode) snprintf(sub, sizeof(sub), "SSP Code: %s", st.ssp_code);
      else snprintf(sub, sizeof(sub), "Sig:%d/5 Bat:%d/5 UR:%lu", st.phone_signal, st.phone_battery, (unsigned long)st.underruns);
      ui_text(c, 16, 72, 1, Theme::TEXT_DIM, sub);
    }
    const char* rows[5] = {"Pair new phone", "Speed Dial (2-9)", "Test Earpiece (GPIO27)", "Test Speaker (GPIO26)", st.loopback_active ? "Stop Mic Loopback" : "Mic Loopback (<35ms)"};
    const uint8_t top = (s_sel >= 4) ? (uint8_t)(s_sel - 3) : 0;
    for (uint8_t i = 0; i < 4 && (top + i) < 5; i++) {
      ui_rowAt(c, (int16_t)(94 + i * 32), rows[top + i], "", (top + i) == s_sel, Theme::TEXT_DIM, false);
    }
    ui_softkeys(c, "", "Select", "Back");
    return;
  }

  if (s_view == PV_DIALER) {
    ui_header(c, "Dial", st.bt_connected ? "BT Ready" : "No BT");
    if (c.intersects(48, 60)) {
      ui_focusRect(c, 8, 48, 224, 60, 10);
      if (s_dial[0]) ui_labelCentered(c, TFT_W / 2, 70, Theme::TEXT, s_dial, true);
      else ui_textCentered(c, TFT_W / 2, 74, 1, Theme::TEXT_DIM, "Type 0-9 to dial (Hold 0 = +)");
    }
    ui_textCentered(c, TFT_W / 2, 126, 1, Theme::TEXT_DIM, "ACTION / OK: Call or Redial");
    ui_textCentered(c, TFT_W / 2, 144, 1, Theme::TEXT_DIM, "MENU: Pair Phone & Audio Tests");
    ui_pill(c, 56, 174, 128, 30, "ACTION Call", Theme::OK, 0xFFFF);
    ui_softkeys(c, "BT / Test", "Call", s_dial[0] ? "Delete" : "Home");
    return;
  }

  // PV_HUB (Recents)
  ui_header(c, "Phone", st.bt_connected ? "BT On" : "No BT");
  if (c.intersects(40, 24)) {
    ui_pill(c, 4, 43, 72, 18, "Recents", Theme::ACCENT, Theme::ON_ACCENT);
    ui_textCentered(c, 120, 48, 1, Theme::TEXT_DIM, "Keypad");
    ui_textCentered(c, 200, 48, 1, Theme::TEXT_DIM, "BT Test");
  }
  if (s_recentN == 0) {
    ui_drawGlyph24(c, UI_ICON_PHONE, 108, 96, Theme::ACCENT);
    ui_labelCentered(c, TFT_W / 2, 130, Theme::TEXT_DIM, "No calls yet");
    ui_textCentered(c, TFT_W / 2, 152, 1, Theme::TEXT_DIM, "Press 0-9 to dial or MENU for BT");
  } else {
    for (uint8_t i = 0; i < 4 && i < s_recentN; i++) {
      const int16_t y = (int16_t)(66 + i * 38);
      char sub[18];
      if (s_recents[i].dir == 2) ui_copy(sub, sizeof(sub), "Missed");
      else if (s_recents[i].dir == 1) {
        if (s_recents[i].durSec > 0) snprintf(sub, sizeof(sub), "Out %u:%02u", (unsigned)(s_recents[i].durSec / 60), (unsigned)(s_recents[i].durSec % 60));
        else ui_copy(sub, sizeof(sub), "Outgoing");
      } else {
        snprintf(sub, sizeof(sub), "In %u:%02u", (unsigned)(s_recents[i].durSec / 60), (unsigned)(s_recents[i].durSec % 60));
      }
      const char* label = s_recents[i].name[0] ? s_recents[i].name : s_recents[i].number;
      ui_rowAt(c, y, label, sub, i == s_sel, s_recents[i].dir == 2 ? Theme::ERR : Theme::TEXT_DIM, false);
    }
  }
  ui_softkeys(c, "BT / Pair", "Call", "Back");
}
