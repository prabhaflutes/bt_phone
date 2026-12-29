#include "app_quick.h"
#include "sys_ctrl.h"
#include "wifi_manager.h"
#include "web_mirror.h"
#include "gps_logger.h"

enum CtrlItem : uint8_t { CI_WIFI = 0, CI_SILENT, CI_TORCH, CI_DARK, CI_TRACK, CI_LOCK, CI_BRIGHT, CI_VOL, CI_COUNT };

static uint8_t   s_sel = 0;
static ScreenId  s_ret = SCR_HOME;
static UiConfirm s_wifiConf;

ScreenId quick_returnScreen() { return s_ret; }
void quick_enter(ScreenId returnTo) { s_sel = 0; s_ret = (returnTo == SCR_CONTROL) ? SCR_HOME : returnTo; s_wifiConf.active = false; }
bool quick_tick(uint32_t now) { (void)now; return false; }

static void toggleTile(uint8_t tile, bool fromMirror, NavRequest& nav) {
  const SysPrefs& p = sys_prefs();
  switch (tile) {
    case CI_WIFI:
      if (wifi_enabled() && (fromMirror || web_running())) {
        ui_confirmOpen(s_wifiConf, "Turn Wi-Fi off?", "The phone Web Mirror will", "disconnect immediately.", "TURN OFF", "CANCEL", true);
      } else {
        const bool next = !wifi_enabled();
        wifi_setEnabled(next);
        ui_toast(next ? "Wi-Fi on" : "Wi-Fi off", next ? Theme::OK : Theme::WARN, 1500);
      }
      break;
    case CI_SILENT: sys_setMute(!p.mute); ui_toast(sys_prefs().mute ? "Silent on" : "Silent off", sys_prefs().mute ? Theme::WARN : Theme::OK, 1400); break;
    case CI_TORCH:  sys_flashlight(!sys_flashlightOn()); break;
    case CI_DARK:   sys_setThemeIdx(Theme::isDark() ? 0 : 1); break;
    case CI_TRACK:  gpslog_setEnabled(!gpslog_enabled()); ui_toast(gpslog_enabled() ? "Timeline logging on" : "Timeline logging off", gpslog_enabled() ? Theme::OK : Theme::TEXT_DIM, 1500); break;
    case CI_LOCK:   sys_lock(); nav.target = NAV_HOME; break;
  }
}

bool quick_update(uint32_t jp, uint32_t jpr, uint32_t lp, bool fromMirror, NavRequest& nav) {
  if (s_wifiConf.active) {
    if (ui_confirmHandle(s_wifiConf, jp) == 1) { wifi_setEnabled(false); ui_toast("Wi-Fi off", Theme::WARN, 1500); }
    return jp != 0;
  }
  static const uint32_t TK[6] = {KEY_T9_1, KEY_T9_2, KEY_T9_3, KEY_T9_4, KEY_T9_5, KEY_T9_6};
  for (uint8_t i = 0; i < 6; i++) if (jp & TK[i]) { s_sel = i; toggleTile(i, fromMirror, nav); return true; }
  if (lp & KEY_SELECT) {
    nav.target = NAV_SETTINGS;
    if (s_sel == CI_WIFI) nav.param = 1;
    else if (s_sel == CI_DARK || s_sel == CI_BRIGHT) nav.param = 2;
    else if (s_sel == CI_SILENT || s_sel == CI_VOL) nav.param = 3;
    else if (s_sel == CI_TRACK) nav.param = 4;
    else nav.param = 0;
    return true;
  }
  if (jp & (KEY_BACK | KEY_MENU)) { nav.target = NAV_CONTROL; nav.param = 1; return true; }

  bool dirty = false;
  const SysPrefs& p = sys_prefs();
  if (s_sel < 6) {
    if ((jpr & KEY_LEFT)  && (s_sel % 3) > 0) { s_sel--; dirty = true; }
    if ((jpr & KEY_RIGHT) && (s_sel % 3) < 2) { s_sel++; dirty = true; }
    if ((jpr & KEY_UP)    && s_sel >= 3)      { s_sel = (uint8_t)(s_sel - 3); dirty = true; }
    if (jpr & KEY_DOWN)                       { s_sel = (s_sel < 3) ? (uint8_t)(s_sel + 3) : (uint8_t)CI_BRIGHT; dirty = true; }
    if (jp & (KEY_SELECT | KEY_ACTION))       { toggleTile(s_sel, fromMirror, nav); dirty = true; }
  } else {
    const int dir = ((jpr & KEY_RIGHT) ? 1 : 0) - ((jpr & KEY_LEFT) ? 1 : 0);
    if (s_sel == CI_BRIGHT && dir) { sys_setBrightness((uint8_t)constrain((int)p.brightness + dir * 10, 10, 100)); dirty = true; }
    else if (s_sel == CI_VOL && dir) { sys_setVolume((uint8_t)constrain((int)p.volume + dir * 10, 0, 100)); dirty = true; }
    if (jpr & KEY_UP)   { s_sel = (s_sel == CI_VOL) ? (uint8_t)CI_BRIGHT : 3; dirty = true; }
    if ((jpr & KEY_DOWN) && s_sel == CI_BRIGHT) { s_sel = CI_VOL; dirty = true; }
  }
  return dirty;
}

static void drawCtrlTile(StripCanvas& c, uint8_t idx, int16_t x, int16_t y, UiIcon icon, const char* label, bool on, bool focused) {
  if (!c.intersects(y, 48)) return;
  uint16_t fg = on ? Theme::ON_ACCENT : Theme::TEXT, fg2 = on ? Theme::ON_ACCENT : Theme::TEXT_DIM;
  if (on) {
    if (focused) ui_focusBorderOnly(c, x, y, 69, 48, 8, Theme::TEXT, Theme::ACCENT);
    else c.fillRoundRect(x, y, 69, 48, 8, Theme::ACCENT);
  } else {
    if (focused) ui_focusRect(c, x, y, 69, 48, 8);
    else { c.fillRoundRect(x, y, 69, 48, 8, Theme::SURFACE); c.drawRoundRect(x, y, 69, 48, 8, Theme::BORDER); }
  }
  char num[2] = {(char)('1' + idx), '\0'};
  ui_text(c, (int16_t)(x + 5), (int16_t)(y + 4), 1, fg2, num);
  ui_drawGlyph24(c, icon, (int16_t)(x + 22), (int16_t)(y + 4), fg);
  ui_textCentered(c, (int16_t)(x + 34), (int16_t)(y + 29), 1, fg, label);
  ui_textCentered(c, (int16_t)(x + 34), (int16_t)(y + 38), 1, fg2, (idx == CI_LOCK) ? "Press" : (on ? "On" : "Off"));
}

static void drawSliderRow(StripCanvas& c, int16_t y, const char* tag, uint8_t pct, bool focused) {
  if (!c.intersects(y, 32)) return;
  if (focused) ui_focusRect(c, 8, y, 224, 32, 8);
  else { c.fillRoundRect(8, y, 224, 32, 8, Theme::SURFACE); c.drawRoundRect(8, y, 224, 32, 8, Theme::BORDER); }
  ui_text(c, 16, (int16_t)(y + 12), 1, Theme::TEXT, tag);
  ui_bar(c, 58, (int16_t)(y + 12), 134, 8, pct, Theme::ACCENT);
  char b[8]; snprintf(b, sizeof(b), "%u%%", (unsigned)pct);
  ui_textRight(c, 224, (int16_t)(y + 12), 1, Theme::TEXT, b);
}

void quick_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  if (s_wifiConf.active) { ui_confirmDraw(c, s_wifiConf); ui_softkeys(c, "", "OK", "Back"); return; }
  ui_statusBar(c, nullptr);
  const char* ip = web_running() ? web_url() : "Mirror off";
  if (strncmp(ip, "http://", 7) == 0) ip += 7;
  char ipShort[18]; ui_copy(ipShort, sizeof(ipShort), ip);
  size_t il = strlen(ipShort); if (il > 0 && ipShort[il - 1] == '/') ipShort[il - 1] = '\0';
  ui_header(c, "Control", ipShort);
  const SysPrefs& p = sys_prefs();
  drawCtrlTile(c, CI_WIFI,   8,   40, UI_ICON_WIFI,   "Wi-Fi",  wifi_enabled(),     s_sel == CI_WIFI);
  drawCtrlTile(c, CI_SILENT, 85,  40, UI_ICON_SILENT, "Silent", p.mute,             s_sel == CI_SILENT);
  drawCtrlTile(c, CI_TORCH,  162, 40, UI_ICON_TORCH,  "Torch",  sys_flashlightOn(), s_sel == CI_TORCH);
  drawCtrlTile(c, CI_DARK,   8,   96, UI_ICON_MOON,   "Dark",   Theme::isDark(),    s_sel == CI_DARK);
  drawCtrlTile(c, CI_TRACK,  85,  96, UI_ICON_TRACK,  "Track",  gpslog_enabled(),   s_sel == CI_TRACK);
  drawCtrlTile(c, CI_LOCK,   162, 96, UI_ICON_LOCK,   "Lock",   false,              s_sel == CI_LOCK);
  drawSliderRow(c, 152, "Bright", p.brightness, s_sel == CI_BRIGHT);
  drawSliderRow(c, 192, "Volume", p.volume,     s_sel == CI_VOL);
  ui_softkeys(c, "Hold OK: settings", "", "Back");
}
