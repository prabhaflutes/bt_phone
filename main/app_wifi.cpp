#include "app_wifi.h"
#include "wifi_manager.h"
#include "keypad_165.h"
#include "sys_ctrl.h"
#include <Preferences.h>

enum View : uint8_t { V_SCAN, V_SAVED, V_PASS, V_CONN };
enum Menu : uint8_t { M_RESCAN = 1, M_FORGET, M_DISCONNECT, M_SHOWPW, M_MODE };

static View     s_view = V_SCAN, s_retView = V_SCAN;
static uint8_t  s_sel = 0, s_top = 0;
static bool     s_scanning = false, s_showPass = false;
static UiMenu   s_menu;
static T9Engine s_t9;
static char     s_pass[T9_MAX_LEN], s_ssid[33];
static uint32_t s_lastCharAt = 0, s_lastTick = 0;
static uint8_t  s_lastLen = 0, s_lastConn = 0xFF;

struct SavedEntry { char ssid[33]; char pass[64]; };
static SavedEntry s_savedList[WIFI_MAX_SAVED];
static uint8_t    s_savedCount = 0;

static void loadSavedList() {
  memset(s_savedList, 0, sizeof(s_savedList)); s_savedCount = 0;
  Preferences p;
  if (p.begin("wifinet", false)) {
    if (p.getBytesLength("nets") == sizeof(s_savedList)) p.getBytes("nets", s_savedList, sizeof(s_savedList));
    p.end();
  }
  uint8_t w = 0;
  for (uint8_t i = 0; i < WIFI_MAX_SAVED; i++) {
    s_savedList[i].ssid[32] = '\0'; s_savedList[i].pass[63] = '\0';
    if (s_savedList[i].ssid[0]) { if (w != i) s_savedList[w] = s_savedList[i]; w++; }
  }
  s_savedCount = w;
}
static void startScan() { if (!wifi_enabled()) wifi_setEnabled(true); wifi_scanStart(); s_scanning = true; }
void wifiui_enterScan()  { s_view = V_SCAN;  s_retView = V_SCAN;  s_sel = s_top = 0; s_showPass = false; ui_menuClear(s_menu); s_t9.begin(s_pass, sizeof(s_pass)); if (wifi_enabled()) startScan(); else s_scanning = false; }
void wifiui_enterSaved() { s_view = V_SAVED; s_retView = V_SAVED; s_sel = s_top = 0; ui_menuClear(s_menu); loadSavedList(); }
bool wifiui_inPassword() { return s_view == V_PASS; }

static void fixScroll(uint8_t total) {
  if (total == 0) { s_sel = s_top = 0; return; }
  if (s_sel >= total) s_sel = (uint8_t)(total - 1);
  if (s_sel < s_top) s_top = s_sel;
  if (s_sel >= s_top + UI_LIST_ROWS) s_top = (uint8_t)(s_sel - UI_LIST_ROWS + 1);
}
static void beginConnect(const char* ssid, const char* pass, bool save) { ui_copy(s_ssid, sizeof(s_ssid), ssid); wifi_connect(ssid, pass, save); s_view = V_CONN; }

static void selectScanNet(uint8_t i) {
  if (i >= wifi_netCount()) return;
  const WifiNet& n = wifi_net(i);
  ui_copy(s_ssid, sizeof(s_ssid), n.ssid);
  if (wifi_connected() && strcmp(wifi_currentSsid(), n.ssid) == 0) { ui_toast("Already connected", Theme::OK, 1500); return; }
  char pw[64];
  if (wifi_savedPass(n.ssid, pw, sizeof(pw))) { beginConnect(n.ssid, pw, false); memset(pw, 0, sizeof(pw)); }
  else if (!n.secure) beginConnect(n.ssid, "", true);
  else { s_t9.clear(); s_t9.setMode(T9_LOWER); s_showPass = false; s_lastLen = 0; s_lastCharAt = 0; s_view = V_PASS; }
}

uint8_t wifiui_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now) {
  if (s_view == V_CONN) { if (jp & KEY_BACK) { wifi_cancelConnect(); s_view = s_retView; return 1; } return 0; }
  if (s_view == V_PASS) {
    wifi_pauseAutoConnect(4000);
    if (s_menu.active) {
      const int8_t r = ui_menuHandle(s_menu, jp);
      if (r == -3) { sys_lock(); return 1; }
      if (r == -2) return jp ? 1 : 0;
      if (r == M_SHOWPW) s_showPass = !s_showPass; else if (r == M_MODE) s_t9.cycleMode();
      return 1;
    }
    const bool emptyBefore = (s_t9.length() == 0);
    if ((jp & KEY_BACK) && emptyBefore && !(lp & KEY_BACK)) { s_view = s_retView; return 1; }
    if (jp & KEY_HASH) { s_t9.cycleMode(); return 1; }
    bool dirty = s_t9.process(jp & ~KEY_HASH, lp, now);
    if (dirty && s_t9.length() >= s_lastLen && s_t9.length() > 0) s_lastCharAt = millis();
    s_lastLen = s_t9.length();
    if (jp & KEY_MENU) { ui_menuClear(s_menu); ui_menuAdd(s_menu, M_SHOWPW, s_showPass ? "Hide password" : "Show password"); ui_menuAdd(s_menu, M_MODE, "Switch abc/ABC/123"); ui_menuOpen(s_menu); dirty = true; }
    if (jp & (KEY_SELECT | KEY_ACTION)) { if (s_t9.length() == 0) ui_toast("Type password", Theme::WARN, 1500); else beginConnect(s_ssid, s_t9.text(), true); dirty = true; }
    return dirty ? 1 : 0;
  }
  if (s_view == V_SAVED) {
    if (s_menu.active) {
      const int8_t r = ui_menuHandle(s_menu, jp);
      if (r == -3) { sys_lock(); return 1; }
      if (r == -2) return jp ? 1 : 0;
      if (r == M_FORGET && s_sel < s_savedCount) { wifi_forget(s_savedList[s_sel].ssid); loadSavedList(); fixScroll(s_savedCount); ui_toast("Network forgotten", Theme::TEXT_DIM, 1500); }
      else if (r == M_DISCONNECT) wifi_disconnect();
      return 1;
    }
    if (jp & (KEY_BACK | KEY_LEFT)) return 2;
    bool dirty = false;
    if (s_savedCount > 0) {
      if ((jpr & KEY_DOWN) && s_sel + 1 < s_savedCount) { s_sel++; dirty = true; }
      if ((jpr & KEY_UP) && s_sel > 0)                  { s_sel--; dirty = true; }
      fixScroll(s_savedCount);
      if (jp & (KEY_SELECT | KEY_ACTION | KEY_RIGHT)) { beginConnect(s_savedList[s_sel].ssid, s_savedList[s_sel].pass, false); dirty = true; }
      if (jp & KEY_MENU) { ui_menuClear(s_menu); ui_menuAdd(s_menu, M_FORGET, "Forget network"); if (wifi_connected()) ui_menuAdd(s_menu, M_DISCONNECT, "Disconnect"); ui_menuOpen(s_menu); dirty = true; }
    }
    return dirty ? 1 : 0;
  }
  if (s_menu.active) {
    const int8_t r = ui_menuHandle(s_menu, jp);
    if (r == -3) { sys_lock(); return 1; }
    if (r == -2) return jp ? 1 : 0;
    if (r == M_RESCAN) startScan();
    else if (r == M_DISCONNECT) wifi_disconnect();
    else if (r == M_FORGET && s_sel < wifi_netCount()) { wifi_forget(wifi_net(s_sel).ssid); ui_toast("Forgotten", Theme::TEXT_DIM, 1500); startScan(); }
    return 1;
  }
  if (jp & (KEY_BACK | KEY_LEFT)) return 2;
  bool dirty = false;
  const uint8_t n = wifi_netCount();
  if (n > 0) {
    if ((jpr & KEY_DOWN) && s_sel + 1 < n) { s_sel++; dirty = true; }
    if ((jpr & KEY_UP) && s_sel > 0)       { s_sel--; dirty = true; }
    fixScroll(n);
  }
  if (jp & (KEY_SELECT | KEY_ACTION | KEY_RIGHT)) { if (n > 0) selectScanNet(s_sel); else if (!s_scanning) startScan(); dirty = true; }
  if (jp & KEY_MENU) {
    ui_menuClear(s_menu); ui_menuAdd(s_menu, M_RESCAN, "Scan again");
    if (n > 0 && s_sel < n && wifi_net(s_sel).saved) ui_menuAdd(s_menu, M_FORGET, "Forget network");
    if (wifi_connected()) ui_menuAdd(s_menu, M_DISCONNECT, "Disconnect");
    ui_menuOpen(s_menu); dirty = true;
  }
  return dirty ? 1 : 0;
}

bool wifiui_tick(uint32_t now) {
  (void)now; bool changed = false;
  if (s_view == V_PASS) {
    wifi_pauseAutoConnect(4000);
    if (s_t9.tick(millis())) changed = true;
    if (!s_showPass && s_lastCharAt != 0 && (uint32_t)(millis() - s_lastCharAt) >= 1000UL) { s_lastCharAt = 0; changed = true; }
  }
  if (s_scanning) {
    const int r = wifi_scanPoll();
    if (r >= 0 || r == -2) { s_scanning = false; changed = true; }
    else if ((uint32_t)(millis() - s_lastTick) >= 400) { s_lastTick = millis(); changed = true; }
  }
  if (s_view == V_CONN) {
    const WifiConnState st = wifi_connState();
    if (st == WC_CONNECTED) { ui_toast("Wi-Fi connected", Theme::OK, 2000); s_view = s_retView; if (s_retView == V_SAVED) loadSavedList(); changed = true; }
    else if (st == WC_FAILED) { ui_toast(wifi_failReason(), Theme::ERR, 3000); s_view = s_retView; changed = true; }
    else if ((uint32_t)(millis() - s_lastTick) >= 400) { s_lastTick = millis(); changed = true; }
  }
  const uint8_t cs = (uint8_t)wifi_connected();
  if (cs != s_lastConn) { s_lastConn = cs; changed = true; }
  return changed;
}

void wifiui_draw(StripCanvas& c, bool blankForMirror) {
  c.fillScreen(Theme::BG); ui_statusBar(c, nullptr);
  if (s_view == V_CONN) {
    ui_header(c, "Connecting", "Wi-Fi");
    char b[36]; ui_fitLabel(s_ssid, b, sizeof(b), 210, true);
    ui_labelCentered(c, TFT_W / 2, 92, Theme::ACCENT, b, true);
    ui_textCentered(c, TFT_W / 2, 122, 1, Theme::TEXT_DIM, "Joining network...");
    ui_softkeys(c, "", "", "Cancel"); return;
  }
  if (s_view == V_PASS) {
    ui_header(c, s_ssid, s_t9.modeLabel());
    if (c.intersects(48, 32)) ui_focusRect(c, 8, 48, 224, 32, 8);
    char shown[T9_MAX_LEN + 2]; const uint8_t len = s_t9.length();
    if (blankForMirror) ui_copy(shown, sizeof(shown), "[hidden on mirror]");
    else if (s_showPass) ui_copy(shown, sizeof(shown), s_t9.text());
    else {
      const bool rev = (s_lastCharAt != 0) && ((uint32_t)(millis() - s_lastCharAt) < 1000UL);
      for (uint8_t i = 0; i < len && i < sizeof(shown) - 1; i++) shown[i] = (rev && i + 1 == len) ? s_t9.text()[i] : '*';
      shown[len] = '\0';
    }
    char fit[30]; ui_fitTail(shown, fit, sizeof(fit), 22);
    ui_label(c, 16, 56, Theme::TEXT, fit[0] ? fit : "");
    if (c.intersects(88, 20)) {
      c.fillRoundRect(8, 88, 224, 20, 6, Theme::SURFACE); c.drawRoundRect(8, 88, 224, 20, 6, Theme::BORDER);
      char m[38]; snprintf(m, sizeof(m), "Mode: %s   Len: %u   %s", s_t9.modeLabel(), (unsigned)len, s_showPass ? "Visible" : "Masked");
      ui_text(c, 16, 94, 1, Theme::TEXT_DIM, m);
    }
    ui_info(c, 122, "2-9 letters   0 space   1 symbols");
    ui_info(c, 136, "# mode (abc/ABC/123)   Hold 0-9 digit");
    ui_info(c, 150, "OK connect   BACK delete / cancel");
    ui_softkeys(c, "Options", "Connect", len ? "Delete" : "Cancel");
    if (s_menu.active) ui_menuDraw(c, s_menu);
    return;
  }
  if (s_view == V_SAVED) {
    ui_header(c, "Saved networks", "Wi-Fi");
    if (s_savedCount == 0) ui_labelCentered(c, TFT_W / 2, 110, Theme::TEXT_DIM, "No saved networks");
    else {
      for (uint8_t r = 0; r < UI_LIST_ROWS; r++) {
        const uint8_t idx = (uint8_t)(s_top + r);
        if (idx >= s_savedCount) break;
        const bool cur = wifi_connected() && strcmp(wifi_currentSsid(), s_savedList[idx].ssid) == 0;
        ui_rowAt(c, (int16_t)(40 + r * UI_ROW_H), s_savedList[idx].ssid, cur ? "Connected" : "Saved", idx == s_sel, cur ? Theme::OK : Theme::TEXT_DIM, !cur);
      }
      ui_scrollbar(c, 234, 42, UI_LIST_ROWS * UI_ROW_H - 4, s_savedCount, UI_LIST_ROWS, s_top);
    }
    ui_softkeys(c, s_savedCount ? "Options" : "", s_savedCount ? "Connect" : "", "Back");
    if (s_menu.active) ui_menuDraw(c, s_menu);
    return;
  }
  ui_header(c, "Scan & connect", s_scanning ? "Scanning.." : (wifi_connected() ? "Online" : "Wi-Fi"));
  const uint8_t n = wifi_netCount();
  if (n == 0) ui_labelCentered(c, TFT_W / 2, 108, Theme::TEXT_DIM, s_scanning ? "Scanning networks..." : "No networks found");
  else {
    for (uint8_t r = 0; r < UI_LIST_ROWS; r++) {
      const uint8_t idx = (uint8_t)(s_top + r);
      if (idx >= n) break;
      const WifiNet& w = wifi_net(idx);
      const bool cur = wifi_connected() && strcmp(wifi_currentSsid(), w.ssid) == 0;
      char tag[18];
      if (cur) ui_copy(tag, sizeof(tag), "Connected"); else snprintf(tag, sizeof(tag), "%s%d", w.secure ? "*" : "", (int)w.rssi);
      ui_rowAt(c, (int16_t)(40 + r * UI_ROW_H), w.ssid, tag, idx == s_sel, cur ? Theme::OK : Theme::TEXT_DIM, !cur);
    }
    ui_scrollbar(c, 234, 42, UI_LIST_ROWS * UI_ROW_H - 4, n, UI_LIST_ROWS, s_top);
  }
  ui_softkeys(c, "Options", n > 0 ? "Connect" : "Scan", "Back");
  if (s_menu.active) ui_menuDraw(c, s_menu);
}
