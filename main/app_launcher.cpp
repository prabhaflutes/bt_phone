#include <SD.h>
#include <time.h>
#include <ctype.h>
#include <strings.h>
#include "app_launcher.h"
#include "app_registry.h"
#include "sd_storage.h"
#include "notify.h"
#include "app_loader.h"
#include "wifi_manager.h"
#include "gps_nmea.h"
#include "gps_logger.h"
#include "sys_ctrl.h"
#include "shared_state.h"
#include "app_phone.h"

static bool      s_safe = false;
static uint8_t   s_homeFocus = 0;
static UiMenu    s_dockMenu;
static UiConfirm s_binConf;
static char      s_pendingBinPath[NAV_PATH_MAX] = "";
static uint32_t  s_homeLastTick = 0;
static uint8_t   s_homeLastUnread = 0xFF;

enum DockEditId : uint8_t { DE_LEFT = 1, DE_RIGHT, DE_REPLACE, DE_UNPIN };

void launcher_setSafeMode(bool safe) { s_safe = safe; }
void launcher_appsChanged() { reg_markStale(); }
void launcher_focusDock0() { s_homeFocus = 0; }

void launcher_enter() {
  ui_menuClear(s_dockMenu);
  s_binConf.active = false;
  reg_reloadWeatherCache();
  s_homeLastTick = millis();
  s_homeLastUnread = notify_unread();
}

static bool launchOrConfirmBin(const AppItem& a, NavRequest& nav) {
  if (a.kind != AK_BUILTIN && s_safe) { ui_toast("Safe mode: apps off", Theme::WARN, 2500); return false; }
  if (a.kind == AK_BIN) {
    snprintf(s_pendingBinPath, sizeof(s_pendingBinPath), "%s/%s", APPS_DIR, a.file);
    ui_confirmOpen(s_binConf, "Restart device?", "This app restarts the device.", "Wi-Fi and mirror will stop.", "LAUNCH", "CANCEL", true);
    return false;
  }
  return reg_launchItem(a, nav, false);
}

static void launchDockSlot(uint8_t slot, NavRequest& nav) {
  if (slot >= DOCK_SLOTS) return;
  const char* id = dock_get(slot);
  if (!id[0]) { nav.target = NAV_DRAWER_PICK; nav.param = slot; return; }
  const int8_t idx = reg_findById(id);
  if (idx < 0) { ui_toast(sd_ready() ? "App not installed" : "Insert SD card", Theme::WARN, 2000); return; }
  launchOrConfirmBin(reg_item((uint8_t)idx), nav);
}

static void openLiveCard(NavRequest& nav) {
  if (phone_callActiveOrRinging()) { nav.target = NAV_PHONE; nav.param = 2; return; }
  if (gpslog_enabled()) { nav.target = NAV_MAP; return; }
  if (sys_prefs().liveCardSrc == LC_GPS) { nav.target = NAV_GPS; return; }
  const int8_t wi = reg_findById("bapp:weather.bapp");
  if (wi >= 0) reg_launchItem(reg_item((uint8_t)wi), nav, false);
  else nav.target = wifi_connected() ? NAV_STORE : NAV_WIFI;
}

bool launcher_poll() { return reg_scanStep(4); }

bool launcher_tick(uint32_t now) {
  if ((uint32_t)(now - s_homeLastTick) < 1000) return false;
  s_homeLastTick = now;
  const uint8_t u = notify_unread();
  if (u != s_homeLastUnread) { s_homeLastUnread = u; return true; }
  return gpslog_enabled();
}

bool launcher_update(uint32_t jp, uint32_t jpr, uint32_t lp, NavRequest& nav) {
  if (s_binConf.active) {
    if (ui_confirmHandle(s_binConf, jp) == 1 && s_pendingBinPath[0]) {
      ui_copy(nav.path, sizeof(nav.path), s_pendingBinPath); nav.force = false; nav.target = NAV_LAUNCH_APP;
    }
    return jp != 0;
  }
  if (s_dockMenu.active) {
    const int8_t r = ui_menuHandle(s_dockMenu, jp);
    if (r == -3) { sys_lock(); return true; }
    if (r == -2) return jp != 0;
    if (r == DE_LEFT && s_homeFocus > 0 && s_homeFocus < DOCK_SLOTS) { dock_swap(s_homeFocus, (uint8_t)(s_homeFocus - 1)); s_homeFocus--; }
    else if (r == DE_RIGHT && s_homeFocus + 1 < DOCK_SLOTS) { dock_swap(s_homeFocus, (uint8_t)(s_homeFocus + 1)); s_homeFocus++; }
    else if (r == DE_REPLACE && s_homeFocus < DOCK_SLOTS) { nav.target = NAV_DRAWER_PICK; nav.param = s_homeFocus; }
    else if (r == DE_UNPIN && s_homeFocus < DOCK_SLOTS) { dock_clear(s_homeFocus); ui_toast("Unpinned", Theme::TEXT_DIM, 1400); }
    return true;
  }
  if (lp & KEY_HASH) {
    const bool m = !sys_prefs().mute;
    sys_setMute(m);
    ui_toast(m ? "Silent mode ON" : "Silent mode OFF", m ? Theme::WARN : Theme::OK, 1500);
    return true;
  }
  if ((lp & KEY_SELECT) && s_homeFocus < DOCK_SLOTS && dock_get(s_homeFocus)[0]) {
    ui_menuClear(s_dockMenu);
    if (s_homeFocus > 0) ui_menuAdd(s_dockMenu, DE_LEFT, "Move left");
    if (s_homeFocus + 1 < DOCK_SLOTS) ui_menuAdd(s_dockMenu, DE_RIGHT, "Move right");
    ui_menuAdd(s_dockMenu, DE_REPLACE, "Replace pin");
    ui_menuAdd(s_dockMenu, DE_UNPIN, "Unpin");
    ui_menuOpen(s_dockMenu);
    return true;
  }
  // Feature-phone instant dialing from Home: pressing 0-9, *, # (or hold 0 for +) dials immediately!
  char dialCh = 0;
  if (lp & KEY_0)         dialCh = '+';
  else if (jp & KEY_0)    dialCh = '0';
  else if (jp & KEY_T9_1) dialCh = '1';
  else if (jp & KEY_T9_2) dialCh = '2';
  else if (jp & KEY_T9_3) dialCh = '3';
  else if (jp & KEY_T9_4) dialCh = '4';
  else if (jp & KEY_T9_5) dialCh = '5';
  else if (jp & KEY_T9_6) dialCh = '6';
  else if (jp & KEY_T9_7) dialCh = '7';
  else if (jp & KEY_T9_8) dialCh = '8';
  else if (jp & KEY_T9_9) dialCh = '9';
  else if (jp & KEY_STAR) dialCh = '*';
  else if (jp & KEY_HASH) dialCh = '#';
  if (dialCh) {
    nav.target = NAV_PHONE; nav.param = 1; nav.path[0] = dialCh; nav.path[1] = '\0';
    return true;
  }
  if (jp & KEY_ACTION) {
    nav.target = NAV_PHONE; nav.param = phone_callActiveOrRinging() ? 2 : 0;
    return true;
  }

  if (jp & KEY_MENU) { nav.target = NAV_CONTROL; return true; }
  if (jp & KEY_BACK) { nav.target = NAV_NOTIF;   return true; }
  if (jp & KEY_HOME) { s_homeFocus = 0;          return true; }

  bool dirty = false;
  if (s_homeFocus < DOCK_SLOTS) {
    if ((jpr & KEY_LEFT)  && s_homeFocus > 0)              { s_homeFocus--; dirty = true; }
    if ((jpr & KEY_RIGHT) && s_homeFocus + 1 < DOCK_SLOTS) { s_homeFocus++; dirty = true; }
    if (jp & KEY_UP)                                       { s_homeFocus = 4; dirty = true; }
    if (jp & KEY_DOWN)                                     { nav.target = NAV_DRAWER; dirty = true; }
    if (jp & KEY_SELECT)                                   { launchDockSlot(s_homeFocus, nav); dirty = true; }
  } else {
    if (jp & KEY_DOWN)   { s_homeFocus = 0; dirty = true; }
    if (jp & KEY_SELECT) { openLiveCard(nav); dirty = true; }
  }
  return dirty;
}

static void drawLiveCard(StripCanvas& c, bool focused) {
  if (!c.intersects(104, 50)) return;
  const int16_t cx = 8, cy = 106, cw = 224, ch = 46;
  char pTitle[28] = "", pSub[36] = "", pId[28] = "";
  const bool isPhone = phone_liveCardInfo(pTitle, sizeof(pTitle), pSub, sizeof(pSub), pId, sizeof(pId));
  const bool isTrack = !isPhone && gpslog_enabled();
  const bool isCrit  = (!isTrack) && ((gShared.batteryPct >= 0 && gShared.batteryPct <= 15) || !sd_ready());
  const bool isGps   = (!isTrack && !isCrit && sys_prefs().liveCardSrc == LC_GPS);

  uint16_t cardBg = Theme::WEATHER_CARD, tileBg = Theme::WEATHER_TILE, ink1 = 0x18A8, ink2 = 0x52ED;
  UiIcon icon = UI_ICON_WEATHER;
  char line1[32] = "", line2[34] = "";

  if (isPhone) {
    cardBg = Theme::SURFACE; tileBg = Theme::OK;
    ink1 = Theme::TEXT; ink2 = Theme::OK; icon = UI_ICON_PHONE;
    ui_copy(line1, sizeof(line1), pTitle);
    ui_copy(line2, sizeof(line2), pSub);
  } else if (isTrack) {
    cardBg = Theme::SURFACE; tileBg = Theme::ERR; ink1 = Theme::TEXT; ink2 = Theme::TEXT_DIM; icon = UI_ICON_TRACK;
    const GpsLogStatus& ls = gpslog_status();
    ui_copy(line1, sizeof(line1), "Recording timeline");
    snprintf(line2, sizeof(line2), "%lu pts  %s", (unsigned long)ls.logged, gps_hasFix(millis()) ? "GPS fix" : "Searching GPS");
  } else if (isCrit) {
    cardBg = Theme::SURFACE; tileBg = Theme::ERR; ink1 = Theme::ERR; ink2 = Theme::TEXT_DIM; icon = UI_ICON_NOTIF;
    if (!sd_ready()) { ui_copy(line1, sizeof(line1), "SD card missing"); ui_copy(line2, sizeof(line2), "Insert SD for maps & apps"); }
    else { snprintf(line1, sizeof(line1), "Battery low (%d%%)", (int)gShared.batteryPct); ui_copy(line2, sizeof(line2), "Connect charger soon"); }
  } else if (isGps) {
    cardBg = Theme::SURFACE; tileBg = ui_iconColor(UI_ICON_MAP, nullptr); ink1 = Theme::TEXT; ink2 = Theme::TEXT_DIM; icon = UI_ICON_GPS;
    const GpsData& g = gps_data();
    if (gps_hasFix(millis())) {
      snprintf(line1, sizeof(line1), "GPS Fix  %u sats", (unsigned)g.sats);
      snprintf(line2, sizeof(line2), "%.4f, %.4f", (double)g.latE7 * 1e-7, (double)g.lonE7 * 1e-7);
    } else {
      ui_copy(line1, sizeof(line1), gps_receiving(millis()) ? "GPS Searching..." : "GPS not detected");
      ui_copy(line2, sizeof(line2), "OK for Location & Time");
    }
  } else {
    const WeatherSnap& w = reg_weatherCache();
    if (w.valid) { snprintf(line1, sizeof(line1), "%.10s %.18s", w.temp, w.cond); ui_copy(line2, sizeof(line2), w.updated); }
    else if (!wifi_connected()) { ui_copy(line1, sizeof(line1), "Weather offline"); ui_copy(line2, sizeof(line2), "Connect Wi-Fi for weather"); }
    else { ui_copy(line1, sizeof(line1), "Weather ready"); ui_copy(line2, sizeof(line2), "Press OK to open & update"); }
  }

  if (focused) ui_focusBorderOnly(c, cx, cy, cw, ch, 8, Theme::ACCENT, cardBg);
  else { c.fillRoundRect(cx, cy, cw, ch, 8, cardBg); if (cardBg == Theme::SURFACE) c.drawRoundRect(cx, cy, cw, ch, 8, Theme::BORDER); }
  c.fillRoundRect((int16_t)(cx + 7), (int16_t)(cy + 7), 32, 32, 8, tileBg);
  ui_drawGlyph24(c, icon, (int16_t)(cx + 11), (int16_t)(cy + 11), 0xFFFF);

  char b1[26], b2[30];
  ui_fitLabel(line1, b1, sizeof(b1), 174, true);
  ui_label(c, (int16_t)(cx + 46), (int16_t)(cy + 8), ink1, b1, true);
  ui_fitText(line2, b2, sizeof(b2), 28);
  ui_text(c, (int16_t)(cx + 46), (int16_t)(cy + 30), 1, ink2, b2);
}

void launcher_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  if (s_binConf.active) { ui_confirmDraw(c, s_binConf); ui_softkeys(c, "", "OK", "Back"); return; }

  ui_drawSkyArtwork(c);
  ui_statusBar(c, s_safe ? "SAFE" : nullptr, true, true);

  char clk[10], dt[28];
  const time_t t = time(nullptr);
  if (t > 1700000000L) {
    struct tm tmv; localtime_r(&t, &tmv);
    snprintf(clk, sizeof(clk), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    static const char* const kDay[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const kMon[12] = {"January", "February", "March", "April", "May", "June",
                                         "July", "August", "September", "October", "November", "December"};
    snprintf(dt, sizeof(dt), "%s, %d %s", kDay[tmv.tm_wday % 7], tmv.tm_mday, kMon[tmv.tm_mon % 12]);
  } else { ui_copy(clk, sizeof(clk), "--:--"); ui_copy(dt, sizeof(dt), "Time not set"); }
  ui_clockCentered(c, TFT_W / 2, 28, 0xFFFF, clk);
  ui_labelCentered(c, TFT_W / 2, 78, Theme::DATE_SKY, dt, false, 1);

  drawLiveCard(c, s_homeFocus == 4);

  if (c.intersects(156, 66)) {
    c.fillRoundRect(6, 156, 228, 66, 12, Theme::DOCK_TRAY);
    c.drawRoundRect(6, 156, 228, 66, 12, Theme::BORDER);
    for (uint8_t n = 0; n < DOCK_SLOTS; n++) {
      const int16_t dx = (int16_t)(8 + n * 56);
      if (s_homeFocus == n) ui_focusRect(c, dx, 160, 56, 60, 8);
      const char* id = dock_get(n);
      const int8_t idx = id[0] ? reg_findById(id) : -1;
      if (!id[0]) {
        c.fillRoundRect((int16_t)(dx + 8), 164, 40, 40, 8, Theme::BG);
        c.drawRoundRect((int16_t)(dx + 8), 164, 40, 40, 8, Theme::BORDER);
        ui_drawGlyph24(c, UI_ICON_PLUS, (int16_t)(dx + 16), 172, Theme::TEXT_DIM);
        ui_textCentered(c, (int16_t)(dx + 28), 208, 1, Theme::TEXT_DIM, "Add");
      } else if (idx < 0) {
        c.fillRoundRect((int16_t)(dx + 8), 164, 40, 40, 8, Theme::BORDER);
        ui_drawGlyph24(c, ui_iconForAppId(id), (int16_t)(dx + 16), 172, Theme::TEXT_DIM);
        ui_textCentered(c, (int16_t)(dx + 28), 208, 1, Theme::TEXT_DIM, "SD?");
      } else {
        const AppItem& a = reg_item((uint8_t)idx);
        ui_appIcon(c, (UiIcon)a.icon, (int16_t)(dx + 8), 164, 40, a.name[0], a.color);
        char lbl[10]; ui_fitText(a.name, lbl, sizeof(lbl), 8);
        ui_textCentered(c, (int16_t)(dx + 28), 208, 1, Theme::TEXT, lbl);
      }
    }
  }

  if (c.intersects(224, 16)) {
    c.fillRect(0, 224, TFT_W, 16, Theme::BG);
    ui_text(c, 8, 228, 1, Theme::TEXT_DIM, "Control");
    ui_textCentered(c, TFT_W / 2, 228, 1, Theme::TEXT, "v Apps");
    const uint8_t un = notify_unread();
    if (un > 0) {
      char ab[14]; snprintf(ab, sizeof(ab), "Alerts %u", (unsigned)un);
      const int16_t w = (int16_t)(ui_textWidth(ab, 1) + 10);
      ui_pill(c, (int16_t)(232 - w), 225, w, 14, ab, Theme::ERR, 0xFFFF);
    } else ui_textRight(c, 232, 228, 1, Theme::TEXT_DIM, "Alerts");
  }
  if (s_dockMenu.active) ui_menuDraw(c, s_dockMenu);
}

// =====================================================================
//  APP DRAWER (3x3 paged grid)
// =====================================================================
static constexpr uint8_t DRW_PER_PAGE = 9;
static uint8_t   s_drwSel = 0;
static uint32_t  s_drwLeftAt = 0;
static int8_t    s_pickSlot = -1;
static UiMenu    s_drwMenu;
static UiConfirm s_drwDelConf;
static bool      s_replaceMode = false;
static char      s_replaceAppId[36] = "";
static bool      s_infoMode = false;

enum DrwMenuId : uint8_t { DM_PIN = 1, DM_SORT, DM_INFO, DM_UNINSTALL };

void drawer_enter(int8_t pickDockSlot) {
  s_pickSlot = pickDockSlot; ui_menuClear(s_drwMenu);
  s_drwDelConf.active = false; s_binConf.active = false; s_replaceMode = false; s_infoMode = false;
  if (pickDockSlot >= 0 || s_drwLeftAt == 0 || (uint32_t)(millis() - s_drwLeftAt) > 30000UL) s_drwSel = 0;
  const uint8_t n = reg_count();
  if (n > 0 && s_drwSel >= n) s_drwSel = (uint8_t)(n - 1);
}
void drawer_leave() { s_drwLeftAt = millis(); s_pickSlot = -1; s_replaceMode = false; s_infoMode = false; }
bool drawer_tick(uint32_t now) { (void)now; return reg_scanStep(4); }

static void jumpLetterGroup(uint8_t digit) {
  static const char kFirst[8] = {'A', 'D', 'G', 'J', 'M', 'P', 'T', 'W'};
  if (digit < 2 || digit > 9 || reg_sortRecent()) return;
  const char target = kFirst[digit - 2];
  for (uint8_t i = 0; i < reg_count(); i++) {
    if ((char)toupper((unsigned char)reg_item(i).name[0]) >= target) { s_drwSel = i; return; }
  }
}

bool drawer_update(uint32_t jp, uint32_t jpr, uint32_t lp, NavRequest& nav) {
  if (s_binConf.active) {
    if (ui_confirmHandle(s_binConf, jp) == 1 && s_pendingBinPath[0]) {
      ui_copy(nav.path, sizeof(nav.path), s_pendingBinPath); nav.force = false; nav.target = NAV_LAUNCH_APP;
    }
    return jp != 0;
  }
  if (s_drwDelConf.active) {
    if (ui_confirmHandle(s_drwDelConf, jp) == 1 && s_drwSel < reg_count()) {
      const AppItem a = reg_item(s_drwSel);
      if (a.kind != AK_BUILTIN) {
        char p[64]; snprintf(p, sizeof(p), "%s/%s", APPS_DIR, a.file);
        if (sd_ready() && SD.remove(p)) { loader_forgetCache(p); dock_removeId(a.id); reg_markStale(); ui_toast("Uninstalled", Theme::OK, 1800); }
        else ui_toast("Delete failed", Theme::ERR, 2000);
      }
    }
    return jp != 0;
  }
  if (s_infoMode) { if (jp & (KEY_BACK | KEY_SELECT | KEY_ACTION)) { s_infoMode = false; return true; } return false; }
  if (s_replaceMode) {
    if (jp & KEY_BACK) { s_replaceMode = false; return true; }
    static const uint32_t RK[4] = {KEY_T9_1, KEY_T9_2, KEY_T9_3, KEY_T9_4};
    for (uint8_t i = 0; i < 4; i++) if (jp & RK[i]) { dock_set(i, s_replaceAppId); s_replaceMode = false; ui_toast("Pinned to Home", Theme::OK, 1600); return true; }
    return false;
  }
  if (s_drwMenu.active) {
    const int8_t r = ui_menuHandle(s_drwMenu, jp);
    if (r == -3) { sys_lock(); return true; }
    if (r == -2) return jp != 0;
    if (r == DM_PIN && s_drwSel < reg_count()) {
      const AppItem& a = reg_item(s_drwSel);
      if (dock_findId(a.id) >= 0) ui_toast("Already on dock", Theme::TEXT_DIM, 1500);
      else {
        const int8_t emp = dock_findEmpty();
        if (emp >= 0) { dock_set((uint8_t)emp, a.id); ui_toast("Pinned to Home", Theme::OK, 1600); }
        else { ui_copy(s_replaceAppId, sizeof(s_replaceAppId), a.id); s_replaceMode = true; }
      }
    } else if (r == DM_SORT) { reg_setSortRecent(!reg_sortRecent()); s_drwSel = 0; ui_toast(reg_sortRecent() ? "Sorted: Recent" : "Sorted: A-Z", Theme::ACCENT, 1400); }
    else if (r == DM_INFO && s_drwSel < reg_count()) s_infoMode = true;
    else if (r == DM_UNINSTALL && s_drwSel < reg_count()) {
      const AppItem& a = reg_item(s_drwSel);
      if (a.kind == AK_BUILTIN) ui_toast("Built-in app", Theme::WARN, 1500);
      else ui_confirmOpen(s_drwDelConf, "Uninstall?", a.name, "Deletes app from SD card.", "DELETE", "CANCEL", true);
    }
    return true;
  }

  const uint8_t n = reg_count();
  if (jp & KEY_BACK) { nav.target = NAV_HOME; return true; }
  if (n == 0) return false;

  static const uint32_t NUMK[9] = {KEY_T9_1, KEY_T9_2, KEY_T9_3, KEY_T9_4, KEY_T9_5, KEY_T9_6, KEY_T9_7, KEY_T9_8, KEY_T9_9};
  for (uint8_t i = 1; i < 9; i++) if (lp & NUMK[i]) { jumpLetterGroup((uint8_t)(i + 1)); return true; }

  const uint8_t page = (uint8_t)(s_drwSel / DRW_PER_PAGE);
  for (uint8_t i = 0; i < 9; i++) {
    if (jp & NUMK[i]) {
      const uint8_t targetIdx = (uint8_t)(page * DRW_PER_PAGE + i);
      if (targetIdx < n) {
        s_drwSel = targetIdx;
        if (s_pickSlot >= 0) { dock_set((uint8_t)s_pickSlot, reg_item(targetIdx).id); ui_toast("Pinned to Home", Theme::OK, 1500); nav.target = NAV_HOME; }
        else launchOrConfirmBin(reg_item(targetIdx), nav);
        return true;
      }
    }
  }

  if ((jp & KEY_STAR) && page > 0) { s_drwSel = (uint8_t)((page - 1) * DRW_PER_PAGE); return true; }
  if ((jp & KEY_HASH) && (uint8_t)((page + 1) * DRW_PER_PAGE) < n) { s_drwSel = (uint8_t)((page + 1) * DRW_PER_PAGE); return true; }

  bool dirty = false;
  if ((jpr & KEY_RIGHT) && s_drwSel + 1 < n) { s_drwSel++; dirty = true; }
  if ((jpr & KEY_LEFT)  && s_drwSel > 0)     { s_drwSel--; dirty = true; }
  if (jpr & KEY_DOWN) {
    if (s_drwSel + 3 < n) { s_drwSel = (uint8_t)(s_drwSel + 3); dirty = true; }
    else if (s_drwSel + 1 < n) { s_drwSel = (uint8_t)(n - 1); dirty = true; }
  }
  if (jpr & KEY_UP) {
    if (s_drwSel < 3) { if (jp & KEY_UP) { nav.target = NAV_HOME; dirty = true; } }
    else { s_drwSel = (uint8_t)(s_drwSel - 3); dirty = true; }
  }
  if (jp & (KEY_SELECT | KEY_ACTION)) {
    if (s_pickSlot >= 0) { dock_set((uint8_t)s_pickSlot, reg_item(s_drwSel).id); ui_toast("Pinned to Home", Theme::OK, 1500); nav.target = NAV_HOME; }
    else launchOrConfirmBin(reg_item(s_drwSel), nav);
    dirty = true;
  }
  if ((jp & KEY_MENU) && s_pickSlot < 0) {
    const AppItem& a = reg_item(s_drwSel);
    ui_menuClear(s_drwMenu);
    ui_menuAdd(s_drwMenu, DM_PIN, "Pin to Home");
    ui_menuAdd(s_drwMenu, DM_SORT, reg_sortRecent() ? "Sort: A-Z" : "Sort: Recent");
    ui_menuAdd(s_drwMenu, DM_INFO, "App info");
    if (a.kind != AK_BUILTIN) ui_menuAdd(s_drwMenu, DM_UNINSTALL, "Uninstall");
    ui_menuOpen(s_drwMenu);
    dirty = true;
  }
  return dirty;
}

void drawer_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  if (s_binConf.active)    { ui_confirmDraw(c, s_binConf); ui_softkeys(c, "", "OK", "Back"); return; }
  if (s_drwDelConf.active) { ui_confirmDraw(c, s_drwDelConf); ui_softkeys(c, "", "OK", "Back"); return; }

  ui_statusBar(c, nullptr);
  const uint8_t n = reg_count();
  const uint8_t page = (uint8_t)(s_drwSel / DRW_PER_PAGE);
  const uint8_t pages = (uint8_t)((n + DRW_PER_PAGE - 1) / DRW_PER_PAGE);
  char meta[24];
  if (s_pickSlot >= 0) snprintf(meta, sizeof(meta), "Slot %u  %u/%u", (unsigned)(s_pickSlot + 1), (unsigned)(page + 1), (unsigned)(pages ? pages : 1));
  else snprintf(meta, sizeof(meta), "%s  %u/%u", reg_sortRecent() ? "Recent" : "A-Z", (unsigned)(page + 1), (unsigned)(pages ? pages : 1));
  ui_header(c, s_pickSlot >= 0 ? "Pin app" : "Apps", meta);

  if (s_replaceMode) {
    if (c.intersects(54, 138)) { c.fillRoundRect(14, 54, 212, 138, 12, Theme::SURFACE); c.drawRoundRect(14, 54, 212, 138, 12, Theme::ACCENT); }
    ui_labelCentered(c, TFT_W / 2, 62, Theme::TEXT, "Replace dock pin", true);
    for (uint8_t i = 0; i < 4; i++) {
      const int8_t idx = reg_findById(dock_get(i));
      char row[32]; snprintf(row, sizeof(row), "%u. %s", (unsigned)(i + 1), idx >= 0 ? reg_item((uint8_t)idx).name : "Empty");
      ui_label(c, 26, (int16_t)(88 + i * 22), Theme::TEXT, row);
    }
    ui_textCentered(c, TFT_W / 2, 178, 1, Theme::TEXT_DIM, "Press 1-4 to replace  BACK cancel");
    return;
  }
  if (s_infoMode && s_drwSel < n) {
    const AppItem& a = reg_item(s_drwSel);
    if (c.intersects(54, 130)) { c.fillRoundRect(14, 54, 212, 130, 12, Theme::SURFACE); c.drawRoundRect(14, 54, 212, 130, 12, Theme::BORDER); }
    ui_appIcon(c, (UiIcon)a.icon, 24, 66, 40, a.name[0], a.color);
    ui_label(c, 74, 70, Theme::TEXT, a.name, true);
    ui_text(c, 74, 92, 1, Theme::TEXT_DIM, a.kind == AK_BUILTIN ? "Built-in app" : (a.kind == AK_BAPP ? "Instant app (.bapp)" : "Native app (.bin)"));
    ui_text(c, 24, 120, 1, Theme::TEXT_DIM, a.id);
    if (a.file[0]) { char sz[40]; snprintf(sz, sizeof(sz), "/apps/%.30s", a.file); ui_text(c, 24, 134, 1, Theme::TEXT_DIM, sz); }
    ui_textCentered(c, TFT_W / 2, 166, 1, Theme::ACCENT, "Press OK or BACK");
    return;
  }

  for (uint8_t k = 0; k < DRW_PER_PAGE; k++) {
    const uint8_t idx = (uint8_t)(page * DRW_PER_PAGE + k);
    if (idx >= n) break;
    const AppItem& a = reg_item(idx);
    const int16_t cx = (int16_t)((k % 3) * 80);
    const int16_t cy = (int16_t)(40 + (k / 3) * 64);
    if (!c.intersects(cy, 64)) continue;
    if (idx == s_drwSel) ui_focusRect(c, (int16_t)(cx + 4), (int16_t)(cy + 1), 72, 60, 8);
    const int16_t ix = (int16_t)(cx + 20), iy = (int16_t)(cy + 4);
    ui_appIcon(c, (UiIcon)a.icon, ix, iy, 40, a.name[0], a.color);
    if (a.kind == AK_BIN && c.intersects(iy, 12)) {
      c.fillCircle((int16_t)(ix + 37), (int16_t)(iy + 4), 5, Theme::WARN);
      ui_text(c, (int16_t)(ix + 35), (int16_t)(iy + 1), 1, 0xFFFF, "R");
    }
    char lbl[14]; ui_fitText(a.name, lbl, sizeof(lbl), 12);
    ui_textCentered(c, (int16_t)(cx + 40), (int16_t)(cy + 48), 1, Theme::TEXT, lbl);
  }
  if (!sd_ready() && c.intersects(204, 14)) ui_textCentered(c, TFT_W / 2, 206, 1, Theme::WARN, "Insert SD card for more apps");
  if (pages > 1 && c.intersects(232, 8)) {
    if (pages > 7) {
      c.fillRect(40, 235, 160, 3, Theme::BORDER);
      const int16_t bw = (int16_t)(160 / pages);
      c.fillRect((int16_t)(40 + page * bw), 235, bw < 8 ? 8 : bw, 3, Theme::ACCENT);
    } else {
      const int16_t totalW = (int16_t)(12 + (pages - 1) * 9);
      int16_t px = (int16_t)(TFT_W / 2 - totalW / 2);
      for (uint8_t p = 0; p < pages; p++) {
        if (p == page) { c.fillRoundRect(px, 234, 12, 4, 2, Theme::ACCENT); px = (int16_t)(px + 16); }
        else           { c.fillCircle((int16_t)(px + 2), 236, 2, Theme::BORDER); px = (int16_t)(px + 9); }
      }
    }
  }
  if (s_drwMenu.active) ui_menuDraw(c, s_drwMenu);
}
