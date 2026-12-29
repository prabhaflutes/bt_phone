#include <SD.h>
#include <esp_system.h>
#include "app_settings.h"
#include "settings_store.h"
#include "sys_ctrl.h"
#include "gps_logger.h"
#include "gps_nmea.h"
#include "time_sync.h"
#include "sd_storage.h"
#include "busy_pump.h"
#include "shared_state.h"
#include "wifi_manager.h"
#include "web_mirror.h"
#include "app_wifi.h"
#include "app_gps.h"
#include "app_registry.h"
#include "app_map.h"
#include "app_store.h"

enum Page : uint8_t {
  PG_ROOT = 0, PG_WIFI, PG_WIFI_SCAN, PG_WIFI_SAVED, PG_MIRROR, PG_MIRROR_PIN,
  PG_DISPLAY, PG_APPEAR, PG_SOUND, PG_HOME_KEYS, PG_EDIT_DOCK,
  PG_LOCATION, PG_GPS_STATUS, PG_TRACKS, PG_TIME, PG_SET_TIME,
  PG_STORAGE, PG_ABOUT, PG_RESET
};

struct StackFrame { Page page; uint8_t sel; uint8_t top; };
static StackFrame s_stack[6];
static uint8_t    s_depth = 0;
static Page       s_page = PG_ROOT;
static uint8_t    s_sel = 0, s_top = 0;
static ScreenId   s_retScreen = SCR_HOME;

static UiConfirm  s_conf;
static uint8_t    s_confTag = 0;
static bool       s_sdBusy = false;
static uint32_t   s_lastTick = 0;
static uint32_t   s_resetHoldAt = 0;
static char       s_pinBuf[6] = "";
static uint8_t    s_pinLen = 0;

static constexpr uint8_t MAX_TRACKS = 16;
static char       s_tracks[MAX_TRACKS][28];
static uint32_t   s_trackSz[MAX_TRACKS];
static uint8_t    s_trackN = 0;

ScreenId settings_returnScreen() { return s_retScreen; }

static void loadTracks() {
  s_trackN = 0;
  if (!sd_ready()) return;
  File d = SD.open(TRACK_DIR);
  if (!d || !d.isDirectory()) { if (d) d.close(); return; }
  while (s_trackN < MAX_TRACKS) {
    File f = d.openNextFile();
    if (!f) break;
    if (!f.isDirectory()) {
      ui_copy(s_tracks[s_trackN], sizeof(s_tracks[0]), sd_baseName(f.name()));
      s_trackSz[s_trackN] = (uint32_t)f.size();
      s_trackN++;
    }
    f.close();
  }
  d.close();
}

static void pushPage(Page next) {
  if (s_depth < 6) s_stack[s_depth++] = {s_page, s_sel, s_top};
  s_page = next; s_sel = 0; s_top = 0; s_resetHoldAt = 0;
  if (next == PG_WIFI_SCAN)  wifiui_enterScan();
  if (next == PG_WIFI_SAVED) wifiui_enterSaved();
  if (next == PG_GPS_STATUS) gpsui_enterStatus(s_retScreen == SCR_MAP ? "Map" : "Location");
  if (next == PG_SET_TIME)   gpsui_enterSetTime();
  if (next == PG_TRACKS)     loadTracks();
  if (next == PG_APPEAR)     s_sel = Theme::isDark() ? 1 : 0;
  if (next == PG_MIRROR_PIN) { ui_copy(s_pinBuf, sizeof(s_pinBuf), sys_prefs().mirrorPin); s_pinLen = (uint8_t)strlen(s_pinBuf); }
}

static bool popPage() {
  s_resetHoldAt = 0;
  if (s_depth == 0) return false;
  const StackFrame& f = s_stack[--s_depth];
  s_page = f.page; s_sel = f.sel; s_top = f.top;
  return true;
}

void settings_enter(uint8_t entryPage, ScreenId returnTo) {
  s_depth = 0; s_page = PG_ROOT; s_sel = s_top = 0; s_retScreen = returnTo;
  s_conf.active = false; s_confTag = 0; s_resetHoldAt = 0; s_lastTick = millis();
  switch (entryPage) {
    case 1: pushPage(PG_WIFI);       break;
    case 2: pushPage(PG_DISPLAY);    break;
    case 3: pushPage(PG_SOUND);      break;
    case 4: pushPage(PG_LOCATION);   break;
    case 5: s_page = PG_GPS_STATUS;  gpsui_enterStatus(returnTo == SCR_MAP ? "Map" : "Location"); break;
    case 6: pushPage(PG_HOME_KEYS);  break;
    case 7: pushPage(PG_STORAGE);    break;
    case 8: pushPage(PG_ABOUT);      break;
    default: break;
  }
}

bool settings_inPassword() { return (s_page == PG_WIFI_SCAN && wifiui_inPassword()) || s_page == PG_MIRROR_PIN; }

static uint8_t pageItemCount(Page pg) {
  switch (pg) {
    case PG_ROOT:      return 7;
    case PG_WIFI:      return 4;
    case PG_MIRROR:    return 3;
    case PG_DISPLAY:   return 4;
    case PG_APPEAR:    return 2;
    case PG_SOUND:     return 2;
    case PG_HOME_KEYS: return 3;
    case PG_EDIT_DOCK: return 4;
    case PG_LOCATION:  return 4;
    case PG_TRACKS:    return s_trackN;
    case PG_TIME:      return 3;
    case PG_STORAGE:   return 4;
    case PG_ABOUT:     return 2;
    case PG_RESET:     return 2;
    default:           return 0;
  }
}
static bool isSliderRow(Page pg, uint8_t sel) { return (pg == PG_DISPLAY && sel == 1) || (pg == PG_SOUND && sel == 0); }
static bool isNavRow(Page pg, uint8_t sel) {
  if (pg == PG_ROOT || pg == PG_EDIT_DOCK) return true;
  if (pg == PG_WIFI) return sel >= 1;
  if (pg == PG_MIRROR) return sel == 2;
  if (pg == PG_DISPLAY || pg == PG_HOME_KEYS) return sel == 0;
  if (pg == PG_LOCATION) return sel == 0 || sel == 2 || sel == 3;
  if (pg == PG_TIME) return sel == 2;
  if (pg == PG_ABOUT) return sel == 1;
  return false;
}
static void fixScroll(uint8_t total) {
  if (total == 0) { s_sel = s_top = 0; return; }
  if (s_sel >= total) s_sel = (uint8_t)(total - 1);
  if (s_sel < s_top) s_top = s_sel;
  if (s_sel >= s_top + UI_LIST_ROWS) s_top = (uint8_t)(s_sel - UI_LIST_ROWS + 1);
}

bool settings_tick(uint32_t now) {
  if (s_page == PG_WIFI_SCAN || s_page == PG_WIFI_SAVED) return wifiui_tick(now);
  if (s_page == PG_GPS_STATUS || s_page == PG_SET_TIME)  return gpsui_tick(now);
  if (s_page == PG_RESET && s_resetHoldAt != 0) return true;
  if (s_page == PG_ABOUT && (uint32_t)(millis() - s_lastTick) >= 1000) { s_lastTick = millis(); return true; }
  return false;
}

static void activateRow(bool fromMirror, NavRequest& nav) {
  const SysPrefs& p = sys_prefs();
  switch (s_page) {
    case PG_ROOT:
      if (s_sel == 0) pushPage(PG_WIFI); else if (s_sel == 1) pushPage(PG_DISPLAY);
      else if (s_sel == 2) pushPage(PG_SOUND); else if (s_sel == 3) pushPage(PG_HOME_KEYS);
      else if (s_sel == 4) pushPage(PG_LOCATION); else if (s_sel == 5) pushPage(PG_STORAGE);
      else if (s_sel == 6) pushPage(PG_ABOUT);
      break;
    case PG_WIFI:
      if (s_sel == 0) {
        if (wifi_enabled() && (fromMirror || web_running())) { s_confTag = 1; ui_confirmOpen(s_conf, "Turn Wi-Fi off?", "Phone Web Mirror will", "disconnect immediately.", "TURN OFF", "CANCEL", true); }
        else wifi_setEnabled(!wifi_enabled());
      } else if (s_sel == 1) pushPage(PG_WIFI_SCAN);
      else if (s_sel == 2) pushPage(PG_WIFI_SAVED);
      else if (s_sel == 3) pushPage(PG_MIRROR);
      break;
    case PG_MIRROR:
      if (s_sel == 0) sys_setMirrorOn(!p.mirrorOn);
      else if (s_sel == 1 && web_running()) ui_toast(web_url(), Theme::ACCENT, 3000);
      else if (s_sel == 2) pushPage(PG_MIRROR_PIN);
      break;
    case PG_DISPLAY:
      if (s_sel == 0) pushPage(PG_APPEAR);
      else if (s_sel == 2) sys_setTimeoutIdx((uint8_t)((p.timeoutIdx + 1) % 4));
      else if (s_sel == 3) sys_setLockOnTimeout(!p.lockOnTimeout);
      break;
    case PG_APPEAR: sys_setThemeIdx(s_sel); ui_toast(Theme::name(s_sel), Theme::ACCENT, 1200); break;
    case PG_SOUND:  if (s_sel == 1) sys_setMute(!p.mute); break;
    case PG_HOME_KEYS:
      if (s_sel == 0) pushPage(PG_EDIT_DOCK);
      else if (s_sel == 1) sys_setLiveCardSrc((uint8_t)((p.liveCardSrc + 1) % 2));
      else if (s_sel == 2) sys_setAux1Action((uint8_t)((p.aux1Action + 1) % 4));
      break;
    case PG_EDIT_DOCK: nav.target = NAV_DRAWER_PICK; nav.param = s_sel; break;
    case PG_LOCATION:
      if (s_sel == 0) pushPage(PG_GPS_STATUS);
      else if (s_sel == 1) gpslog_setEnabled(!gpslog_enabled());
      else if (s_sel == 2) pushPage(PG_TRACKS);
      else if (s_sel == 3) pushPage(PG_TIME);
      break;
    case PG_TRACKS:
      if (s_sel < s_trackN) { s_confTag = 4; ui_confirmOpen(s_conf, "Delete track?", s_tracks[s_sel], "Removes CSV file from SD.", "DELETE", "CANCEL", true); }
      break;
    case PG_TIME:
      if (s_sel == 0) sys_setAutoTime(!p.autoTime);
      else if (s_sel == 1) { if (wifi_connected()) { time_onWifiConnected(); ui_toast("NTP sync requested", Theme::OK, 1800); } else ui_toast("Connect Wi-Fi first", Theme::WARN, 1800); }
      else if (s_sel == 2) pushPage(PG_SET_TIME);
      break;
    case PG_STORAGE:
      if (s_sel == 1 && sd_ready()) { s_sdBusy = true; busy_pump(true); sd_usageRefresh(); s_sdBusy = false; ui_toast("SD usage updated", Theme::OK, 1500); }
      else if (s_sel == 2) { s_confTag = 2; ui_confirmOpen(s_conf, "Clear map cache?", "Deletes all offline tiles", "in /maps on the SD card.", "CLEAR", "CANCEL", true); }
      else if (s_sel == 3) { s_confTag = 3; ui_confirmOpen(s_conf, "Clear store cache?", "Deletes cached app list.", "Installed apps stay safe.", "CLEAR", "CANCEL", false); }
      break;
    case PG_ABOUT: if (s_sel == 1) pushPage(PG_RESET); break;
    default: break;
  }
}

bool settings_update(uint32_t jp, uint32_t jpr, uint32_t lp, bool physOkHeld, bool fromMirror, uint32_t now, NavRequest& nav) {
  (void)lp;
  if (s_conf.active) {
    if (ui_confirmHandle(s_conf, jp) == 1) {
      if (s_confTag == 1) { wifi_setEnabled(false); ui_toast("Wi-Fi off", Theme::WARN, 1500); }
      else if (s_confTag == 2) { map_clearCache(); ui_toast("Map cache cleared", Theme::OK, 1800); }
      else if (s_confTag == 3) { if (sd_ready()) SD.remove(APPS_DIR "/_store.json"); ui_toast("Store cache cleared", Theme::OK, 1800); }
      else if (s_confTag == 4 && s_sel < s_trackN) {
        char p[48]; snprintf(p, sizeof(p), TRACK_DIR "/%s", s_tracks[s_sel]);
        if (sd_ready() && SD.remove(p)) { loadTracks(); fixScroll(s_trackN); ui_toast("Track deleted", Theme::OK, 1500); }
      }
    }
    return jp != 0;
  }
  if (s_page == PG_WIFI_SCAN || s_page == PG_WIFI_SAVED) {
    const uint8_t r = wifiui_update(jp, jpr, lp, now);
    if (r == 2) { if (!popPage()) nav.target = NAV_HOME; return true; }
    return r == 1;
  }
  if (s_page == PG_GPS_STATUS || s_page == PG_SET_TIME) {
    const uint8_t r = gpsui_update(jp, jpr);
    if (r == 2) { if (!popPage()) nav.target = (s_retScreen == SCR_MAP) ? NAV_MAP : NAV_HOME; return true; }
    return r == 1;
  }
  if (s_page == PG_MIRROR_PIN) {
    if (jp & KEY_BACK) { if (s_pinLen > 0) { s_pinBuf[--s_pinLen] = '\0'; return true; } popPage(); return true; }
    static const uint32_t DK[10] = {KEY_0, KEY_T9_1, KEY_T9_2, KEY_T9_3, KEY_T9_4, KEY_T9_5, KEY_T9_6, KEY_T9_7, KEY_T9_8, KEY_T9_9};
    for (uint8_t d = 0; d < 10; d++) if ((jp & DK[d]) && s_pinLen < 4) { s_pinBuf[s_pinLen++] = (char)('0' + d); s_pinBuf[s_pinLen] = '\0'; return true; }
    if (jp & (KEY_SELECT | KEY_ACTION)) {
      if (s_pinLen == 0 || s_pinLen == 4) { sys_setMirrorPin(s_pinBuf); ui_toast(s_pinLen == 4 ? "Mirror PIN set" : "Mirror PIN off", Theme::OK, 1800); popPage(); }
      else ui_toast("Enter 4 digits or clear", Theme::WARN, 1800);
      return true;
    }
    return false;
  }
  if (s_page == PG_RESET) {
    if (jp & KEY_BACK)  { popPage(); return true; }
    if (jp & KEY_LEFT)  { s_sel = 0; s_resetHoldAt = 0; return true; }
    if (jp & KEY_RIGHT) { s_sel = 1; s_resetHoldAt = 0; return true; }
    if (s_sel == 0 && (jp & (KEY_SELECT | KEY_ACTION))) { popPage(); return true; }
    if (s_sel == 1) {
      if (fromMirror && (jp & KEY_SELECT)) { ui_toast("Use physical OK button", Theme::ERR, 2200); return true; }
      if (physOkHeld) {
        if (s_resetHoldAt == 0) s_resetHoldAt = millis() ? millis() : 1;
        if ((uint32_t)(millis() - s_resetHoldAt) >= 3000UL) { gpslog_flushNow(); settings_factoryReset(); }
        return true;
      } else if (s_resetHoldAt != 0) { s_resetHoldAt = 0; return true; }
    }
    return false;
  }

  const uint8_t total = pageItemCount(s_page);
  bool dirty = false;
  static const uint32_t NUMK[9] = {KEY_T9_1, KEY_T9_2, KEY_T9_3, KEY_T9_4, KEY_T9_5, KEY_T9_6, KEY_T9_7, KEY_T9_8, KEY_T9_9};
  for (uint8_t i = 0; i < 9; i++) {
    if ((jp & NUMK[i]) && i < total) {
      s_sel = i; fixScroll(total);
      if (isNavRow(s_page, s_sel)) activateRow(fromMirror, nav);
      return true;
    }
  }
  if (total > 0) {
    if ((jpr & KEY_DOWN) && s_sel + 1 < total) { s_sel++; fixScroll(total); dirty = true; }
    if ((jpr & KEY_UP) && s_sel > 0)           { s_sel--; fixScroll(total); dirty = true; }
  }
  const SysPrefs& p = sys_prefs();
  if (isSliderRow(s_page, s_sel)) {
    const int dir = ((jpr & KEY_RIGHT) ? 1 : 0) - ((jpr & KEY_LEFT) ? 1 : 0);
    if (dir) {
      if (s_page == PG_DISPLAY) sys_setBrightness((uint8_t)constrain((int)p.brightness + dir * 10, 10, 100));
      else if (s_page == PG_SOUND) sys_setVolume((uint8_t)constrain((int)p.volume + dir * 10, 0, 100));
      dirty = true;
    }
  } else {
    if (jp & KEY_LEFT) { if (!popPage()) nav.target = NAV_HOME; return true; }
    if ((jp & KEY_RIGHT) && isNavRow(s_page, s_sel)) { activateRow(fromMirror, nav); return true; }
  }
  if (jp & (KEY_SELECT | KEY_ACTION)) { activateRow(fromMirror, nav); dirty = true; }
  if (jp & KEY_BACK) { if (!popPage()) nav.target = NAV_HOME; return true; }
  return dirty;
}

static void drawRoot(StripCanvas& c) {
  ui_header(c, "Settings", "v" BASEOS_VERSION_STR);
  const SysPrefs& p = sys_prefs();
  char v[20];
  if (wifi_connected()) ui_fitText(wifi_currentSsid(), v, sizeof(v), 12);
  else ui_copy(v, sizeof(v), wifi_enabled() ? "On" : "Off");
  const char* lbls[7] = {"Wi-Fi", "Display", "Sound", "Home & Keys", "Location & Time", "Storage", "About Phone"};
  const char* vals[7] = {v, Theme::name(p.themeIdx), p.mute ? "Silent" : "On", sys_liveCardLabel(p.liveCardSrc), gpslog_enabled() ? "REC" : "GPS", sd_ready() ? sd_typeName() : "No SD", BASEOS_VERSION_STR};
  const char* secs[7] = {"CONNECTIONS", "DEVICE", nullptr, nullptr, "SYSTEM", nullptr, nullptr};
  int16_t y = 40;
  for (uint8_t i = s_top; i < 7 && y + UI_ROW_H <= 224; i++) {
    if (secs[i] && y + 16 + UI_ROW_H <= 224) { ui_sectionAt(c, y, secs[i]); y = (int16_t)(y + 16); }
    ui_rowAt(c, y, lbls[i], vals[i], i == s_sel, (i == 0 && wifi_connected()) ? Theme::OK : Theme::TEXT_DIM, true);
    y = (int16_t)(y + UI_ROW_H);
  }
  ui_scrollbar(c, 234, 42, 180, 7, UI_LIST_ROWS, s_top);
  ui_softkeys(c, "", "Open", "Back");
}

void settings_draw(StripCanvas& c, bool blankForMirror) {
  if (s_conf.active) { ui_confirmDraw(c, s_conf); ui_softkeys(c, "", "OK", "Back"); return; }
  if (s_page == PG_WIFI_SCAN || s_page == PG_WIFI_SAVED) { wifiui_draw(c, blankForMirror); return; }
  if (s_page == PG_GPS_STATUS || s_page == PG_SET_TIME)  { gpsui_draw(c); return; }
  c.fillScreen(Theme::BG); ui_statusBar(c, nullptr);
  const SysPrefs& p = sys_prefs(); char b[40];

  switch (s_page) {
    case PG_ROOT: drawRoot(c); return;
    case PG_WIFI:
      ui_header(c, "Wi-Fi", "Settings");
      ui_rowToggleAt(c, 40, "Wi-Fi", wifi_enabled(), s_sel == 0);
      ui_rowAt(c, 72, "Scan & connect", wifi_connected() ? wifi_currentSsid() : "", s_sel == 1, Theme::OK, true);
      ui_rowAt(c, 104, "Saved networks", "", s_sel == 2, Theme::TEXT_DIM, true);
      ui_rowAt(c, 136, "Web mirror", p.mirrorOn ? (p.mirrorPin[0] ? "PIN" : "On") : "Off", s_sel == 3, p.mirrorOn ? Theme::OK : Theme::TEXT_DIM, true);
      ui_softkeys(c, "", s_sel == 0 ? "Toggle" : "Open", "Back"); return;
    case PG_MIRROR:
      ui_header(c, "Web mirror", "Wi-Fi");
      ui_rowToggleAt(c, 40, "Web mirror", p.mirrorOn, s_sel == 0);
      ui_rowAt(c, 72, "URL", web_running() ? web_url() : "Offline", s_sel == 1, web_running() ? Theme::ACCENT : Theme::TEXT_DIM, false);
      ui_rowAt(c, 104, "Mirror PIN", p.mirrorPin[0] ? "4-digit PIN" : "Off", s_sel == 2, p.mirrorPin[0] ? Theme::OK : Theme::WARN, true);
      ui_info(c, 152, "HTTP mirror has no TLS encryption.");
      ui_info(c, 166, "Set a PIN or turn off on public Wi-Fi.");
      ui_softkeys(c, "", s_sel == 0 ? "Toggle" : "Edit", "Back"); return;
    case PG_MIRROR_PIN:
      ui_header(c, "Mirror PIN", "Web mirror");
      if (c.intersects(48, 32)) ui_focusRect(c, 8, 48, 224, 32, 8);
      if (blankForMirror) ui_labelCentered(c, TFT_W / 2, 56, Theme::TEXT_DIM, "[hidden on mirror]");
      else { snprintf(b, sizeof(b), "%s", s_pinLen ? s_pinBuf : "No PIN (off)"); ui_labelCentered(c, TFT_W / 2, 56, s_pinLen ? Theme::TEXT : Theme::TEXT_DIM, b, true); }
      ui_info(c, 96, "Type 4 digits on 0-9 for a PIN."); ui_info(c, 110, "Leave empty + OK to turn PIN off.");
      ui_softkeys(c, "", "Save", s_pinLen ? "Delete" : "Back"); return;
    case PG_DISPLAY:
      ui_header(c, "Display", "Settings");
      ui_rowAt(c, 40, "Appearance", Theme::name(p.themeIdx), s_sel == 0, Theme::ACCENT, true);
      snprintf(b, sizeof(b), "%u%%", (unsigned)p.brightness);
      ui_rowSliderAt(c, 72, "Brightness", p.brightness, b, s_sel == 1);
      ui_rowAt(c, 104, "Screen timeout", sys_timeoutLabel(p.timeoutIdx), s_sel == 2, Theme::TEXT_DIM, false);
      ui_rowToggleAt(c, 136, "Lock on timeout", p.lockOnTimeout, s_sel == 3);
      ui_softkeys(c, "", s_sel == 1 ? "< / >" : "Select", "Back"); return;
    case PG_APPEAR:
      ui_header(c, "Appearance", "Display");
      ui_rowRadioAt(c, 40, "Light", !Theme::isDark(), s_sel == 0);
      ui_rowRadioAt(c, 72, "Dark",  Theme::isDark(),  s_sel == 1);
      ui_softkeys(c, "", "Apply", "Back"); return;
    case PG_SOUND:
      ui_header(c, "Sound", "Settings");
      snprintf(b, sizeof(b), "%u%%", (unsigned)p.volume);
      ui_rowSliderAt(c, 40, "Volume", p.volume, b, s_sel == 0);
      ui_rowToggleAt(c, 72, "Silent mode", p.mute, s_sel == 1);
      ui_softkeys(c, "", s_sel == 0 ? "< / >" : "Toggle", "Back"); return;
    case PG_HOME_KEYS:
      ui_header(c, "Home & Keys", "Settings");
      ui_rowAt(c, 40, "Edit dock", "4 pins", s_sel == 0, Theme::TEXT_DIM, true);
      ui_rowAt(c, 72, "Live card", sys_liveCardLabel(p.liveCardSrc), s_sel == 1, Theme::ACCENT, false);
      ui_rowAt(c, 104, "AUX1 key", sys_aux1Label(p.aux1Action), s_sel == 2, Theme::ACCENT, false);
      ui_softkeys(c, "", "Change", "Back"); return;
    case PG_EDIT_DOCK:
      ui_header(c, "Edit dock", "Home & Keys");
      for (uint8_t i = 0; i < 4; i++) {
        char lbl[12]; snprintf(lbl, sizeof(lbl), "Slot %u", (unsigned)(i + 1));
        const int8_t idx = reg_findById(dock_get(i));
        ui_rowAt(c, (int16_t)(40 + i * 32), lbl, idx >= 0 ? reg_item((uint8_t)idx).name : "Empty (+)", s_sel == i, Theme::TEXT_DIM, true);
      }
      ui_softkeys(c, "", "Pick app", "Back"); return;
    case PG_LOCATION:
      ui_header(c, "Location & Time", "Settings");
      ui_rowAt(c, 40, "GPS status", gps_hasFix(millis()) ? "Fix" : (gps_receiving(millis()) ? "Search" : "Off"), s_sel == 0, gps_hasFix(millis()) ? Theme::OK : Theme::TEXT_DIM, true);
      ui_rowToggleAt(c, 72, "Keep timeline", gpslog_enabled(), s_sel == 1);
      ui_rowAt(c, 104, "Saved tracks", "", s_sel == 2, Theme::TEXT_DIM, true);
      ui_rowAt(c, 136, "Time", time_sourceName(), s_sel == 3, Theme::TEXT_DIM, true);
      ui_softkeys(c, "", s_sel == 1 ? "Toggle" : "Open", "Back"); return;
    case PG_TRACKS:
      ui_header(c, "Saved tracks", "Location");
      if (s_trackN == 0) ui_labelCentered(c, TFT_W / 2, 108, Theme::TEXT_DIM, "No saved tracks");
      else {
        for (uint8_t r = 0; r < UI_LIST_ROWS; r++) {
          const uint8_t idx = (uint8_t)(s_top + r); if (idx >= s_trackN) break;
          snprintf(b, sizeof(b), "%lu KB", (unsigned long)((s_trackSz[idx] + 512) >> 10));
          ui_rowAt(c, (int16_t)(40 + r * 32), s_tracks[idx], b, idx == s_sel, Theme::TEXT_DIM, false);
        }
        ui_scrollbar(c, 234, 42, UI_LIST_ROWS * 32 - 4, s_trackN, UI_LIST_ROWS, s_top);
      }
      ui_softkeys(c, "", s_trackN ? "Delete" : "", "Back"); return;
    case PG_TIME:
      ui_header(c, "Time", "Location");
      ui_rowToggleAt(c, 40, "Auto (NTP/GPS)", p.autoTime, s_sel == 0);
      ui_rowAt(c, 72, "Sync now (NTP)", wifi_connected() ? "Ready" : "Offline", s_sel == 1, Theme::TEXT_DIM, false);
      ui_rowAt(c, 104, "Set manually", "", s_sel == 2, Theme::TEXT_DIM, true);
      ui_softkeys(c, "", "Select", "Back"); return;
    case PG_STORAGE: {
      ui_header(c, "Storage", "Settings");
      uint64_t used = 0, total = 0; bool known = false;
      if (sd_usage(used, total, &known)) {
        char a[12], t[12]; ui_fmtStorage(t, sizeof(t), total, total);
        if (known) { ui_fmtStorage(a, sizeof(a), used, total); snprintf(b, sizeof(b), "%s / %s", a, t); }
        else snprintf(b, sizeof(b), "%s %s", sd_typeName(), t);
      } else ui_copy(b, sizeof(b), "No SD card");
      ui_rowAt(c, 40, "SD card", b, s_sel == 0, sd_ready() ? Theme::OK : Theme::WARN, false);
      ui_rowAt(c, 72, "Scan usage", s_sdBusy ? "Scanning.." : "Run", s_sel == 1, Theme::ACCENT, false);
      ui_rowAt(c, 104, "Clear map cache", "/maps", s_sel == 2, Theme::TEXT_DIM, false);
      ui_rowAt(c, 136, "Clear store cache", "manifest", s_sel == 3, Theme::TEXT_DIM, false);
      ui_softkeys(c, "", "Select", "Back"); return;
    }
    case PG_ABOUT: {
      // FIXED: Uses boot-cached sys_flashMb() & sys_sketchKb() -> ZERO flash hashing, ZERO watchdog reboot!
      ui_header(c, "About Phone", "Settings");
      int16_t y = 44;
      ui_kv(c, y, "Device", gShared.deviceId, Theme::ACCENT); y += 17;
      snprintf(b, sizeof(b), "BaseOS %s (%u MHz)", BASEOS_VERSION_STR, (unsigned)ESP.getCpuFreqMHz());
      ui_kv(c, y, "OS", b); y += 17;
      ui_kv(c, y, "MAC", gShared.macStr); y += 17;
      snprintf(b, sizeof(b), "%luK free / blk %luK", (unsigned long)(ESP.getFreeHeap() >> 10), (unsigned long)(sys_largestBlock() >> 10));
      ui_kv(c, y, "Heap", b, Theme::OK); y += 17;
      snprintf(b, sizeof(b), "%lu MB / app %lu KB", (unsigned long)sys_flashMb(), (unsigned long)sys_sketchKb());
      ui_kv(c, y, "Flash", b); y += 17;
      const uint32_t s = millis() / 1000UL;
      snprintf(b, sizeof(b), "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)((s / 60) % 60), (unsigned long)(s % 60));
      ui_kv(c, y, "Uptime", b);
      ui_rowAt(c, 184, "Factory reset", "", s_sel == 1, Theme::ERR, true);
      ui_softkeys(c, "", s_sel == 1 ? "Open" : "", "Back"); return;
    }
    case PG_RESET: {
      ui_header(c, "Factory reset", "About Phone");
      ui_info(c, 48, "ERASED: settings, saved Wi-Fi,", Theme::ERR);
      ui_info(c, 60, "home dock pins, preferences.", Theme::ERR);
      ui_info(c, 80, "KEPT SAFE: all SD card files,", Theme::OK);
      ui_info(c, 92, "maps, tracks and /apps.", Theme::OK);
      ui_info(c, 114, "Hold physical OK for 3 s to erase.", Theme::TEXT_DIM);
      if (s_resetHoldAt != 0) {
        const uint32_t el = millis() - s_resetHoldAt;
        ui_bar(c, 24, 134, 192, 8, (uint8_t)((el >= 3000UL) ? 100 : (el * 100UL) / 3000UL), Theme::ERR);
      }
      const int16_t by = 158;
      if (s_sel == 0) ui_focusRect(c, 16, by, 96, 30, 8);
      else { c.fillRoundRect(16, by, 96, 30, 8, Theme::SURFACE); c.drawRoundRect(16, by, 96, 30, 8, Theme::BORDER); }
      ui_labelCentered(c, 64, (int16_t)(by + 8), Theme::TEXT, "Cancel", s_sel == 0);
      if (s_sel == 1) { ui_focusBorderOnly(c, 128, by, 96, 30, 8, Theme::TEXT, Theme::ERR); ui_labelCentered(c, 176, (int16_t)(by + 8), 0xFFFF, "Erase", true); }
      else { c.fillRoundRect(128, by, 96, 30, 8, Theme::SURFACE); c.drawRoundRect(128, by, 96, 30, 8, Theme::BORDER); ui_labelCentered(c, 176, (int16_t)(by + 8), Theme::ERR, "Erase", false); }
      ui_softkeys(c, "L/R select", s_sel == 1 ? "Hold 3s" : "Cancel", "Back"); return;
    }
    default: break;
  }
}
