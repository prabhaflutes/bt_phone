// =====================================================================
//  BaseOS Unified v4.2.0  (Always-On Integrated HFP Phone + StripCanvas UI)
//  ESP-IDF v5.5 + arduino-esp32 3.3.0 (app0 = 2.5 MB, app1 = 1.375 MB)
// =====================================================================
#include <FS.h>
#include <SPI.h>
#include <Wire.h>
#include <SD.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>

#include "baseos_config.h"
#define SHARED_STATE_IMPL
#include "shared_state.h"
#include "screens.h"
#include "display_strip.h"
#include "keypad_165.h"
#include "sd_storage.h"
#include "ui_common.h"
#include "busy_pump.h"
#include "settings_store.h"
#include "gps_nmea.h"
#include "time_sync.h"
#include "gps_logger.h"
#include "notify.h"
#include "sys_ctrl.h"
#include "wifi_manager.h"
#include "web_mirror.h"
#include "app_registry.h"
#include "app_launcher.h"
#include "app_phone.h"
#include "app_tools.h"
#include "app_map.h"
#include "app_store.h"
#include "app_files.h"
#include "app_quick.h"
#include "app_settings.h"
#include "app_loader.h"
#include "app_runtime.h"

// Arduino frees all Bluetooth RAM before setup() unless this returns true,
// which would stop the hands-free phone from starting (Arduino-ESP32 3.3.x).
extern "C" bool btInUse() { return true; }

// The .bapp interpreter and HTTPS run on the loop task; the 8 KB default overflows.
#ifdef SET_LOOP_TASK_STACK_SIZE
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
#endif

// Forward declarations for standard C++ (ESP-IDF component build)
void app_gotoScreen(ScreenId s, uint8_t param);
void app_handleNav(const NavRequest& nav);
void app_presentFrame();
bool app_busyPump(bool force);

DisplayStrip display;
Keypad165    keypad;

ScreenId g_cur = SCR_HOME;
bool     g_dirty = true;
uint32_t g_ignore = 0;
bool     g_safeMode = false;
uint32_t g_frameUs = 0;
uint32_t g_busyCalls = 0;
uint16_t g_battMv = 0;
bool     g_battInit = false;
uint32_t g_lockChordAt = 0;

int8_t app_batteryPercent(uint16_t mv) {
  static const uint16_t kMv[]  = {3300, 3600, 3700, 3750, 3800, 3850, 3950, 4020, 4110, 4200};
  static const uint8_t  kPct[] = {   0,    5,   15,   25,   40,   55,   70,   80,   90,  100};
  if (mv <= kMv[0]) return 0;
  if (mv >= kMv[9]) return 100;
  for (uint8_t i = 1; i < 10; i++) {
    if (mv <= kMv[i]) return (int8_t)(kPct[i - 1] + (uint32_t)(mv - kMv[i - 1]) * (kPct[i] - kPct[i - 1]) / (kMv[i] - kMv[i - 1]));
  }
  return 100;
}

void app_readBattery() {
  uint32_t acc = 0;
  for (uint8_t i = 0; i < BAT_SAMPLES; i++) acc += analogReadMilliVolts(PIN_BAT_ADC);
  int32_t mv = (int32_t)(acc / BAT_SAMPLES) * (int32_t)BAT_DIV_MULT + BAT_TRIM_MV;
  if (mv < 0) mv = 0;
  g_battMv = g_battInit ? (uint16_t)((g_battMv * 3 + mv) / 4) : (uint16_t)mv;
  g_battInit = true;
  const int8_t pct = (g_battMv < BAT_PRESENT_MIN_MV) ? -1 : app_batteryPercent(g_battMv);
  if (gShared.batteryPct != pct) { gShared.batteryPct = pct; shared_seal(); }
}

void app_drawBoot(StripCanvas& c, void* user) { (void)user; ui_bootSplash(c, "Starting BaseOS..."); }

void app_drawFrame(StripCanvas& c, void* user) {
  (void)user;
  if (loader_busy())      { loader_draw(c); return; }
  if (sys_flashlightOn()) { sys_flashDraw(c); return; }
  if (sys_locked() && !phone_isIncomingRinging() && !tools_alertActive()) { sys_lockDraw(c); ui_toastDraw(c); return; }

  const bool blankPw = web_isStreamingMirror();
  switch (g_cur) {
    case SCR_HOME:     launcher_draw(c);          break;
    case SCR_DRAWER:   drawer_draw(c);            break;
    case SCR_CONTROL:  quick_draw(c);             break;
    case SCR_NOTIF:    notify_draw(c);            break;
    case SCR_PHONE:    phone_draw(c);             break;
    case SCR_MEMOS:    memos_draw(c);             break;
    case SCR_TOOLS:    tools_draw(c);             break;
    case SCR_SOS:      sos_draw(c);               break;
    case SCR_MAP:      map_draw(c);               break;
    case SCR_STORE:    store_draw(c);             break;
    case SCR_FILES:    files_draw(c);             break;
    case SCR_SETTINGS: settings_draw(c, blankPw); break;
    case SCR_BAPP:     runtime_draw(c);           break;
  }
  ui_toastDraw(c);
}

void app_presentFrame() {
  if (!sys_screenOff()) { display.render(app_drawFrame); g_frameUs = display.lastFrameUs(); }
  web_frameChanged();
}

bool app_busyPump(bool force) {
  g_busyCalls++;
  gps_poll();
  keypad.update();
  const bool cancel = (keypad.justPressed() & (KEY_BACK | KEY_HOME)) != 0;
  static uint32_t lastDraw = 0;
  if (!runtime_busy() && (force || (uint32_t)(millis() - lastDraw) >= 250)) {
    lastDraw = millis();
    app_presentFrame();
  }
  return cancel;
}

void app_gotoScreen(ScreenId s, uint8_t param) {
  const ScreenId prev = g_cur;
  if (prev == SCR_PHONE && s != SCR_PHONE)   phone_leave();
  if (prev == SCR_MEMOS && s != SCR_MEMOS)   memos_leave();
  if (prev == SCR_TOOLS && s != SCR_TOOLS)   tools_leave();
  if (prev == SCR_SOS   && s != SCR_SOS)     sos_leave();
  if (prev == SCR_MAP && s != SCR_MAP)       map_leave();
  if (prev == SCR_DRAWER && s != SCR_DRAWER) drawer_leave();
  if (prev == SCR_BAPP && s != SCR_BAPP)     runtime_close();
  g_cur = s;
  g_ignore = keypad.held();
  switch (s) {
    case SCR_HOME:     launcher_enter(); break;
    case SCR_DRAWER:   drawer_enter(param == 255 ? -1 : (int8_t)param); break;
    case SCR_CONTROL:  quick_enter(prev); break;
    case SCR_NOTIF:    notify_enter(); break;
    case SCR_PHONE:    phone_enter(param, 0); break;
    case SCR_MEMOS:    memos_enter(); break;
    case SCR_TOOLS:    tools_enter(); break;
    case SCR_SOS:      sos_enter();   break;
    case SCR_MAP:      map_enter(); break;
    case SCR_STORE:    store_enter(); break;
    case SCR_FILES:    files_enter(); break;
    case SCR_SETTINGS: settings_enter(param, prev); break;
    case SCR_BAPP:     break;
  }
  g_dirty = true;
}

void app_launch(const char* path, bool force) {
  if (g_safeMode) { ui_toast("Safe mode: SD apps off", Theme::WARN, 2500); return; }
  if (g_cur == SCR_MAP) map_leave();
  if (!loader_launch(path, force)) {
    const char* why = loader_error();
    ui_toast(why, strcmp(why, "Cancelled") == 0 ? Theme::WARN : Theme::ERR, 4000);
  }
  g_ignore = keypad.held();
}

void app_handleNav(const NavRequest& nav) {
  switch (nav.target) {
    case NAV_HOME:        app_gotoScreen(SCR_HOME, 0); break;
    case NAV_DRAWER:      app_gotoScreen(SCR_DRAWER, 255); break;
    case NAV_DRAWER_PICK: app_gotoScreen(SCR_DRAWER, nav.param); break;
    case NAV_CONTROL:     app_gotoScreen(nav.param == 1 ? quick_returnScreen() : SCR_CONTROL, 0); break;
    case NAV_QUICK:       app_gotoScreen(SCR_CONTROL, 0); break;
    case NAV_NOTIF:       app_gotoScreen(SCR_NOTIF, 0); break;
    case NAV_PHONE:       app_gotoScreen(SCR_PHONE, nav.param); if (nav.param == 1 && nav.path[0]) phone_enter(1, nav.path[0]); break;
    case NAV_MEMOS:       app_gotoScreen(SCR_MEMOS, 0); break;
    case NAV_TOOLS:       app_gotoScreen(SCR_TOOLS, 0); break;
    case NAV_SOS:         app_gotoScreen(SCR_SOS, 0);   break;
    case NAV_MAP:         app_gotoScreen(SCR_MAP, 0); break;
    case NAV_STORE:       app_gotoScreen(SCR_STORE, 0); break;
    case NAV_FILES:       app_gotoScreen(SCR_FILES, 0); break;
    case NAV_SETTINGS:    app_gotoScreen(SCR_SETTINGS, nav.param); break;
    case NAV_WIFI:        app_gotoScreen(SCR_SETTINGS, 1); break;
    case NAV_GPS:         app_gotoScreen(SCR_SETTINGS, 5); break;
    case NAV_LAUNCH_APP:  app_launch(nav.path, nav.force); break;
    case NAV_RUN_BAPP:
      if (g_cur == SCR_MAP) map_leave();
      if (g_cur == SCR_DRAWER) drawer_leave();
      if (runtime_open(nav.path)) { g_cur = SCR_BAPP; g_ignore = keypad.held(); g_dirty = true; }
      break;
    default: break;
  }
}

void setup() {
  pinMode(PIN_NRF_CSN, OUTPUT); digitalWrite(PIN_NRF_CSN, HIGH);
  pinMode(PIN_TFT_CS, OUTPUT);  digitalWrite(PIN_TFT_CS, HIGH);
  pinMode(PIN_SD_CS, OUTPUT);   digitalWrite(PIN_SD_CS, HIGH);
  settings_releaseBluetoothRam();
  notify_setBootQuiet(true);

  Serial.begin(115200);
  delay(20);
  Serial.println("\nBaseOS Unified " BASEOS_VERSION_STR);

  shared_init();
  settings_releaseBluetooth();
  settings_load();
  analogSetPinAttenuation(PIN_BAT_ADC, ADC_11db);

  busy_setPump(app_busyPump);
  display.begin();
  sys_begin(display);
  keypad.begin(KEYPAD_USE_HARDWARE);
  keypad.enableSerialFallback(true);

  for (uint32_t t0 = millis(); millis() - t0 < 80;) keypad.update();
  g_safeMode = keypad.isHeld(KEY_BACK);
  gShared.safeMode = g_safeMode ? 1 : 0;
  shared_seal();
  launcher_setSafeMode(g_safeMode);
  files_setSafeMode(g_safeMode);

  display.render(app_drawBoot);
  sd_mount();
  app_readBattery();

  phone_init();
  tools_init();
  time_begin();
  gps_begin();
  gpslog_begin();
  wifi_begin();
  web_begin(display, keypad, app_drawFrame);
  reg_init();
  store_init();
  map_init();

  notify_setBootQuiet(false);
  notify_loadPending();

  app_gotoScreen(SCR_HOME, 0);
  if (g_safeMode) ui_toast("SAFE MODE", Theme::WARN, 3000);
}

void loop() {
  gps_poll();
  const uint32_t now = millis();
  web_update(now);
  keypad.update();
  const uint32_t busyAtStart = g_busyCalls;

  g_ignore &= keypad.held();
  uint32_t jp  = keypad.justPressed()       & ~g_ignore;
  uint32_t jpr = keypad.pressedOrRepeated() & ~g_ignore;
  uint32_t lp  = keypad.longPressed()       & ~g_ignore;
  const bool fromMirror = keypad.lastWasMirror();

  if (keypad.held() || jp) sys_activity(now);
  if (sys_screenOff()) {
    if (keypad.justPressed() | keypad.held()) { sys_wake(); g_ignore |= keypad.held(); g_dirty = true; }
    jp = jpr = lp = 0;
  }
  if (lp & KEY_AUX1) {
    if (sys_flashlightOn()) sys_flashlight(false);
    sys_wake();
    app_gotoScreen(SCR_SOS, 0);
    g_dirty = true; jp = jpr = lp = 0;
  }
  if (sys_flashlightOn()) {
    if (jp) { sys_flashlight(false); g_ignore |= keypad.held(); g_dirty = true; }
    jp = jpr = lp = 0;
  }
  if (sys_locked()) {
    if (phone_isIncomingRinging()) { if (phone_handleLockedKeys(jp)) g_dirty = true; jp = jpr = lp = 0; }
    else if (tools_alertActive() && jp) { NavRequest tn = {}; if (tools_update(jp, jpr, lp, now, tn)) g_dirty = true; jp = jpr = lp = 0; }
    else if (sys_lockUpdate(jp, now)) g_dirty = true;
    if (!sys_locked()) g_ignore |= keypad.held();
    jp = jpr = lp = 0;
  }

  if (g_lockChordAt && (uint32_t)(now - g_lockChordAt) > LOCK_CHORD_WINDOW_MS) g_lockChordAt = 0;
  if ((jp & KEY_STAR) && g_lockChordAt) { g_lockChordAt = 0; sys_lock(); g_dirty = true; jp = jpr = lp = 0; }
  else if (jp & KEY_MENU) g_lockChordAt = now ? now : 1;
  else if (jp) g_lockChordAt = 0;

  if (jp & KEY_HOME) {
    if (g_cur == SCR_HOME) launcher_focusDock0(); else app_gotoScreen(SCR_HOME, 0);
    g_dirty = true; jp = jpr = lp = 0;
  }
  if ((lp & KEY_MENU) && g_cur != SCR_CONTROL) { app_gotoScreen(SCR_CONTROL, 0); jp = jpr = lp = 0; }
  if (jp & KEY_AUX1) {
    const uint8_t act = sys_prefs().aux1Action;
    if (act == AUX_TORCH)        { sys_flashlight(true); g_dirty = true; }
    else if (act == AUX_CONTROL) app_gotoScreen(SCR_CONTROL, 0);
    else if (act == AUX_MAP)     app_gotoScreen(SCR_MAP, 0);
    jp &= ~KEY_AUX1;
  }
  if ((jp & KEY_ACTION) && ui_toastActive() && ui_toastAction() != NAV_NONE) {
    NavRequest tn = {}; tn.target = ui_toastAction(); ui_toastDismiss(); app_handleNav(tn); jp = jpr = lp = 0;
  }

  const bool physOkHeld = keypad.isPhysHeld(KEY_SELECT);
  if ((jp | jpr | lp) || (g_cur == SCR_SETTINGS && physOkHeld)) {
    NavRequest nav = {}; bool redraw = false;
    switch (g_cur) {
      case SCR_HOME:     redraw = launcher_update(jp, jpr, lp, nav); break;
      case SCR_DRAWER:   redraw = drawer_update(jp, jpr, lp, nav);   break;
      case SCR_CONTROL:  redraw = quick_update(jp, jpr, lp, fromMirror, nav); break;
      case SCR_NOTIF:    redraw = notify_update(jp, jpr, nav);       break;
      case SCR_PHONE:    redraw = phone_update(jp, jpr, lp, now, nav); break;
      case SCR_MEMOS:    redraw = memos_update(jp, jpr, lp, now, nav); break;
      case SCR_TOOLS:    redraw = tools_update(jp, jpr, lp, now, nav); break;
      case SCR_SOS:      redraw = sos_update(jp, jpr, lp, now, nav);   break;
      case SCR_MAP:      redraw = map_update(jp, jpr, lp, now, nav); break;
      case SCR_STORE:    redraw = store_update(jp, jpr, lp, now, nav); break;
      case SCR_FILES:    redraw = files_update(jp, jpr, lp, now, nav); break;
      case SCR_SETTINGS: redraw = settings_update(jp, jpr, lp, physOkHeld, fromMirror, now, nav); break;
      case SCR_BAPP:     redraw = runtime_update(jp, jpr, lp, now, nav); break;
    }
    if (nav.target != NAV_NONE) { app_handleNav(nav); redraw = true; }
    if (redraw) g_dirty = true;
  }

  if (g_dirty) { g_dirty = false; app_presentFrame(); }

  if (sys_prefs().autoTime) time_update(now);
  gpslog_update(now, keypad.held() != 0);
  gps_publishShared();
  sys_tick(now);
  wifi_update(now);
  if (phone_bgTick(now)) {
    sys_wake();
    app_gotoScreen(SCR_PHONE, 2);
    g_dirty = true;
  }
  if (tools_bgTick(now) && !phone_callActiveOrRinging()) {
    sys_wake();
    app_gotoScreen(SCR_TOOLS, 0);
    g_dirty = true;
  }
  if (g_cur != SCR_MAP) map_bgTick(now);  // finish any background 20km tile safely even outside Map
  if (store_bgTick(now, !map_busy() && !runtime_busy() && !loader_busy()) && g_cur == SCR_STORE) g_dirty = true;

  if (g_cur == SCR_HOME     && (launcher_poll() || launcher_tick(now))) g_dirty = true;
  if (g_cur == SCR_DRAWER   && drawer_tick(now))                        g_dirty = true;
  if (g_cur == SCR_CONTROL  && quick_tick(now))                         g_dirty = true;
  if (g_cur == SCR_PHONE    && phone_tick(now))                         g_dirty = true;
  if (g_cur == SCR_MEMOS    && memos_tick(now))                         g_dirty = true;
  if (g_cur == SCR_TOOLS    && tools_tick(now))                         g_dirty = true;
  if (g_cur == SCR_SOS      && sos_tick(now))                           g_dirty = true;
  if (g_cur == SCR_MAP      && map_tick(now))                           g_dirty = true;
  if (g_cur == SCR_STORE    && store_tick(now))                         g_dirty = true;
  if (g_cur == SCR_FILES    && files_tick(now))                         g_dirty = true;
  if (g_cur == SCR_SETTINGS && settings_tick(now))                      g_dirty = true;
  if (g_cur == SCR_BAPP     && runtime_tick(now)) {
    if (!runtime_active()) app_gotoScreen(SCR_HOME, 0);
    else g_dirty = true;
  }

  if (ui_toastTick(now)) g_dirty = true;
  if (notify_takeDirty()) g_dirty = true;

  { static uint8_t lw = 0xFF; if (gShared.wifiConnected != lw) { lw = gShared.wifiConnected; g_dirty = true; } }
  { static uint32_t lm = 0xFFFFFFFFUL; const time_t tn = time(nullptr); const uint32_t mk = (tn > 1700000000L) ? (uint32_t)(tn / 60) : 0; if (mk != lm) { lm = mk; g_dirty = true; } }

  static uint32_t lastStats = 0;
  static int8_t   lastBatt = -2;
  static uint8_t  lastGps = 0xFF;
  if ((uint32_t)(millis() - lastStats) >= STATS_PERIOD_MS) {
    lastStats = millis();
    app_readBattery();
    {
      static bool lowSent = false;
      const int8_t bp = gShared.batteryPct;
      if (bp >= 0 && bp <= (int8_t)BAT_LOW_PCT && !lowSent) { lowSent = true; char b[24]; snprintf(b, sizeof(b), "%d%% remaining", (int)bp); notify_push("Battery low", b, NL_ERR); }
      else if (bp > (int8_t)BAT_LOW_PCT + 5) lowSent = false;
    }
    if (gShared.batteryPct != lastBatt || gShared.gpsFix != lastGps) { lastBatt = gShared.batteryPct; lastGps = gShared.gpsFix; g_dirty = true; }
  }

  if (g_busyCalls != busyAtStart) { g_ignore = keypad.held(); g_dirty = true; }
  if (g_dirty) { g_dirty = false; app_presentFrame(); } else delay(1);
}
