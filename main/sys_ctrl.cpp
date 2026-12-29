#include <Preferences.h>
#include <esp_heap_caps.h>
#include <time.h>
#include "sys_ctrl.h"
#include "shared_state.h"

static SysPrefs      s_p = {80, 2, true, 70, false, 0, LC_WEATHER, AUX_TORCH, true, true, ""};
static DisplayStrip* s_disp = nullptr;
static bool          s_off = false;
static bool          s_flash = false;
static bool          s_locked = false;
static uint32_t      s_lastAct = 0;
static uint32_t      s_chordAt = 0;
static bool          s_saveDue = false;
static uint32_t      s_saveAt = 0;
static uint32_t      s_sketchKb = 0;
static uint32_t      s_flashMb = 4;

static const uint32_t kTimeoutMs[4]  = {15000UL, 30000UL, 60000UL, 0UL};
static const char*    kTimeoutLbl[4] = {"15 s", "30 s", "1 min", "Never"};
static const char*    kLiveLbl[2]    = {"Weather", "GPS"};
static const char*    kAuxLbl[4]     = {"Torch", "Control", "Map", "None"};

static void saveNow() {
  Preferences p;
  if (p.begin("baseos", false)) {
    p.putUChar("bright", s_p.brightness);
    p.putUChar("tmo", s_p.timeoutIdx);
    p.putBool("lktmo", s_p.lockOnTimeout);
    p.putUChar("vol", s_p.volume);
    p.putBool("mute", s_p.mute);
    p.putUChar("theme", s_p.themeIdx);
    p.putUChar("lcard", s_p.liveCardSrc);
    p.putUChar("aux1", s_p.aux1Action);
    p.putBool("autotm", s_p.autoTime);
    p.putBool("miron", s_p.mirrorOn);
    p.putString("mirpin", s_p.mirrorPin);
    p.putUInt("sd_hz", SD_SPI_HZ);
    p.end();
  }
  s_saveDue = false;
}
static void saveLater(uint32_t delayMs = 600) { s_saveDue = true; s_saveAt = millis() + delayMs; }

bool sys_backlightPwm() { return PIN_TFT_BLK >= 0; }
static void blWrite(uint8_t duty) {
  if (PIN_TFT_BLK < 0) return;
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite((uint8_t)PIN_TFT_BLK, duty);
#else
  ledcWrite(7, duty);
#endif
}
static void applyBacklight() {
  if (s_off) { blWrite(0); return; }
  blWrite((uint8_t)((uint32_t)(s_flash ? 100 : s_p.brightness) * 255 / 100));
}
static void panel(bool on) {
  if (!s_disp) return;
  Adafruit_ST7789& t = s_disp->tft();
  if (on) { t.sendCommand(0x11); delay(120); t.sendCommand(0x29); }
  else    { t.sendCommand(0x28); t.sendCommand(0x10); }
}

void sys_begin(DisplayStrip& d) {
  s_disp = &d;
  // Cache flash/sketch size ONCE at boot so About Phone never hashes flash during strip rendering!
  s_flashMb  = (uint32_t)(ESP.getFlashChipSize() >> 20);
  s_sketchKb = (uint32_t)(ESP.getSketchSize() >> 10);

  Preferences p;
  if (p.begin("baseos", false)) {
    s_p.brightness    = p.getUChar("bright", 80);
    s_p.timeoutIdx    = p.getUChar("tmo", 2);
    s_p.lockOnTimeout = p.getBool("lktmo", true);
    s_p.volume        = p.getUChar("vol", 70);
    s_p.mute          = p.getBool("mute", false);
    s_p.themeIdx      = p.getUChar("theme", 0);
    s_p.liveCardSrc   = p.getUChar("lcard", LC_WEATHER);
    s_p.aux1Action    = p.getUChar("aux1", AUX_TORCH);
    s_p.autoTime      = p.getBool("autotm", true);
    s_p.mirrorOn      = p.getBool("miron", true);
    p.getString("mirpin", s_p.mirrorPin, sizeof(s_p.mirrorPin));
    p.end();
  }
  if (s_p.brightness < 10 || s_p.brightness > 100) s_p.brightness = 80;
  if (s_p.timeoutIdx > 3) s_p.timeoutIdx = 2;
  if (s_p.volume > 100) s_p.volume = 70;
  s_p.themeIdx    = (s_p.themeIdx != 0) ? 1 : 0;
  s_p.liveCardSrc = (s_p.liveCardSrc > 1) ? 0 : s_p.liveCardSrc;
  s_p.aux1Action  = (s_p.aux1Action > 3) ? 0 : s_p.aux1Action;
  Theme::apply(s_p.themeIdx);

  if (PIN_TFT_BLK >= 0) {
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    ledcAttach((uint8_t)PIN_TFT_BLK, 5000, 8);
#else
    ledcSetup(7, 5000, 8);
    ledcAttachPin((uint8_t)PIN_TFT_BLK, 7);
#endif
  }
  applyBacklight();
  s_lastAct = millis();
  saveNow();
}

const SysPrefs& sys_prefs() { return s_p; }
uint32_t sys_sketchKb() { return s_sketchKb; }
uint32_t sys_flashMb()  { return s_flashMb; }

void sys_ram(uint64_t& used, uint64_t& total) {
  total = (uint64_t)ESP.getHeapSize() + (uint64_t)ESP.getPsramSize();
  const uint64_t fr = (uint64_t)ESP.getFreeHeap() + (uint64_t)ESP.getFreePsram();
  used = total > fr ? total - fr : 0;
}

void sys_setBrightness(uint8_t pct)   { if (pct < 10) pct = 10; if (pct > 100) pct = 100; s_p.brightness = pct; applyBacklight(); saveLater(); }
void sys_setTimeoutIdx(uint8_t idx)   { s_p.timeoutIdx = idx > 3 ? 3 : idx; saveLater(300); }
void sys_setLockOnTimeout(bool on)    { s_p.lockOnTimeout = on; saveLater(300); }
void sys_setVolume(uint8_t pct)       { s_p.volume = pct > 100 ? 100 : pct; saveLater(); }
void sys_setMute(bool m)              { s_p.mute = m; saveLater(300); }
void sys_setThemeIdx(uint8_t idx)     { s_p.themeIdx = (idx != 0) ? 1 : 0; Theme::apply(s_p.themeIdx); if (s_disp) s_disp->invalidate(); saveLater(300); }
void sys_setLiveCardSrc(uint8_t src)  { s_p.liveCardSrc = src > 1 ? 0 : src; saveLater(300); }
void sys_setAux1Action(uint8_t act)   { s_p.aux1Action = act > 3 ? 0 : act; saveLater(300); }
void sys_setAutoTime(bool on)         { s_p.autoTime = on; saveLater(300); }
void sys_setMirrorOn(bool on)         { s_p.mirrorOn = on; saveLater(200); }
void sys_setMirrorPin(const char* p)  { ui_copy(s_p.mirrorPin, sizeof(s_p.mirrorPin), p ? p : ""); saveLater(200); }

uint8_t     sys_effectiveVolume()             { return s_p.mute ? 0 : s_p.volume; }
uint32_t    sys_largestBlock()                { return (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT); }
const char* sys_timeoutLabel(uint8_t idx)     { return kTimeoutLbl[idx > 3 ? 3 : idx]; }
const char* sys_liveCardLabel(uint8_t src)    { return kLiveLbl[src > 1 ? 0 : src]; }
const char* sys_aux1Label(uint8_t act)        { return kAuxLbl[act > 3 ? 0 : act]; }

void sys_activity(uint32_t now) { (void)now; s_lastAct = millis(); }
bool sys_screenOff() { return s_off; }
void sys_wake() { if (!s_off) return; s_off = false; panel(true); if (s_disp) s_disp->invalidate(); applyBacklight(); s_lastAct = millis(); }

bool sys_tick(uint32_t now) {
  if (s_saveDue && (int32_t)(millis() - s_saveAt) >= 0) saveNow();
  if (s_off || s_flash) return false;
  uint32_t limit = kTimeoutMs[s_p.timeoutIdx];
  if (s_locked && (limit == 0 || limit > LOCK_SLEEP_MS)) limit = LOCK_SLEEP_MS;
  if (limit == 0) return false;
  (void)now;
  if ((uint32_t)(millis() - s_lastAct) < limit) return false;
  if (s_p.lockOnTimeout && !s_locked) s_locked = true;
  s_off = true;
  applyBacklight();
  panel(false);
  return true;
}

void sys_flashlight(bool on) { s_flash = on; applyBacklight(); s_lastAct = millis(); }
bool sys_flashlightOn() { return s_flash; }
void sys_flashDraw(StripCanvas& c) { c.fillScreen(0xFFFF); }

void sys_lock() { s_locked = true; s_chordAt = 0; s_lastAct = millis(); }
bool sys_locked() { return s_locked; }

bool sys_lockUpdate(uint32_t jp, uint32_t now) {
  (void)now;
  bool dirty = false;
  if (s_chordAt && (uint32_t)(millis() - s_chordAt) > LOCK_CHORD_WINDOW_MS) { s_chordAt = 0; dirty = true; }
  if (jp & KEY_MENU) { s_chordAt = millis() ? millis() : 1; dirty = true; }
  else if ((jp & KEY_STAR) && s_chordAt) { s_locked = false; s_chordAt = 0; ui_toast("Unlocked", Theme::OK, 1200); return true; }
  else if (jp) { if (s_chordAt) dirty = true; s_chordAt = 0; }
  return dirty;
}

void sys_lockDraw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  ui_drawSkyArtwork(c);
  ui_statusBar(c, nullptr, true, true);
  char clk[10], dt[28];
  const time_t t = time(nullptr);
  if (t > 1700000000L) {
    struct tm tmv;
    localtime_r(&t, &tmv);
    snprintf(clk, sizeof(clk), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    static const char* const kDay[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const kMon[12] = {"January", "February", "March", "April", "May", "June",
                                         "July", "August", "September", "October", "November", "December"};
    snprintf(dt, sizeof(dt), "%s, %d %s", kDay[tmv.tm_wday % 7], tmv.tm_mday, kMon[tmv.tm_mon % 12]);
  } else {
    ui_copy(clk, sizeof(clk), "--:--");
    ui_copy(dt, sizeof(dt), "Time not set");
  }
  ui_clockCentered(c, TFT_W / 2, 28, 0xFFFF, clk);
  ui_labelCentered(c, TFT_W / 2, 78, Theme::DATE_SKY, dt, false, 1);

  if (c.intersects(108, 42)) {
    c.fillRoundRect(8, 108, 224, 42, 8, Theme::SURFACE);
    c.drawRoundRect(8, 108, 224, 42, 8, Theme::BORDER);
    ui_drawGlyph24(c, UI_ICON_LOCK, 16, 117, Theme::WEATHER_TILE);
    ui_label(c, 48, 121, Theme::TEXT, "Locked", true);
  }
  if (c.intersects(158, 42)) {
    const uint16_t cardBg = ui_statusUnread ? Theme::WEATHER_CARD : Theme::SURFACE;
    const uint16_t fg = ui_statusUnread ? 0x18A8 : Theme::TEXT_DIM;
    c.fillRoundRect(8, 158, 224, 42, 8, cardBg);
    if (!ui_statusUnread) c.drawRoundRect(8, 158, 224, 42, 8, Theme::BORDER);
    ui_drawGlyph24(c, UI_ICON_NOTIF, 16, 167, ui_statusUnread ? Theme::WEATHER_TILE : Theme::TEXT_DIM);
    char nb[28];
    if (ui_statusUnread) snprintf(nb, sizeof(nb), "%u Notification%s", (unsigned)ui_statusUnread, ui_statusUnread == 1 ? "" : "s");
    else ui_copy(nb, sizeof(nb), "No notifications");
    ui_label(c, 48, 171, fg, nb, ui_statusUnread != 0);
  }
  if (c.intersects(220, 20)) {
    if (s_chordAt) ui_pill(c, 52, 221, 136, 16, "Now press *", Theme::ACCENT, Theme::ON_ACCENT);
    else           ui_textCentered(c, TFT_W / 2, 226, 1, Theme::TEXT_DIM, "MENU then * to unlock");
  }
}
