#include <time.h>
#include <math.h>
#include <strings.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include "ui_common.h"
#include "baseos_clock_font.h"
#include "baseos_icons.h"
#include "shared_state.h"
#include "app_image.h"
#include "sys_ctrl.h"
#include "gps_logger.h"
#include "gps_nmea.h"
#if BASEOS_NET
#include "wifi_manager.h"
#endif

uint8_t ui_statusUnread = 0;
static char s_statCenter[14] = "";
static uint16_t s_statPillCol = 0;
void ui_setStatusCenter(const char* text, uint16_t pillCol) {
  ui_copy(s_statCenter, sizeof(s_statCenter), text ? text : "");
  s_statPillCol = pillCol;
}

static constexpr int16_t CAP = 13;

struct ThemeDef {
  const char* name;
  uint16_t bg, bar, surface, surfaceHi, border, shine;
  uint16_t text, textDim, accent, sel, onAccent;
  uint16_t ok, warn, err, violet, teal, pink;
  uint16_t sky, hill1, hill2, dockTray;
};

static const ThemeDef kThemes[Theme::COUNT] = {
  {
    "Light",
    0xFFBD, 0xFFFF, 0xFFFF, 0xEF7D, 0xD6DC, 0xFFFF,
    0x18A8, 0x52ED, 0x0B19, 0xDF5F, 0xFFFF,
    0x13C7, 0x8A80, 0xB965, 0x621B, 0x0B90, 0xC12B,
    0x4998, 0x3955, 0x3111, 0xFFFF
  },
  {
    "Dark",
    0x0000, 0x18E4, 0x18E4, 0x2146, 0x31C8, 0x31C8,
    0xF7BE, 0x9D16, 0x5D5F, 0x1189, 0x0083,
    0x4EB0, 0xFD88, 0xFB4C, 0x621B, 0x0B90, 0xC12B,
    0x28ED, 0x20CB, 0x1888, 0x18E4
  }
};

static const uint16_t kAppPal[9] = {
  0x0BC9, 0x0B38, 0xC12B, 0x621B, 0xDA41, 0x8AC0, 0x2C47, 0xC945, 0x0B90
};

static uint8_t s_themeIdx = 0;

namespace Theme {
uint16_t BG           = kThemes[0].bg;
uint16_t BAR          = kThemes[0].bar;
uint16_t SURFACE      = kThemes[0].surface;
uint16_t SURFACE_HI   = kThemes[0].surfaceHi;
uint16_t BORDER       = kThemes[0].border;
uint16_t SHINE        = kThemes[0].shine;
uint16_t TEXT         = kThemes[0].text;
uint16_t TEXT_DIM     = kThemes[0].textDim;
uint16_t ACCENT       = kThemes[0].accent;
uint16_t SEL          = kThemes[0].sel;
uint16_t ACCENT_DIM   = kThemes[0].sel;
uint16_t ON_ACCENT    = kThemes[0].onAccent;
uint16_t OK           = kThemes[0].ok;
uint16_t OK_TEXT      = kThemes[0].ok;
uint16_t WARN         = kThemes[0].warn;
uint16_t ERR          = kThemes[0].err;
uint16_t VIOLET       = kThemes[0].violet;
uint16_t TEAL         = kThemes[0].teal;
uint16_t PINK         = kThemes[0].pink;
uint16_t SKY          = kThemes[0].sky;
uint16_t HILL1        = kThemes[0].hill1;
uint16_t HILL2        = kThemes[0].hill2;
uint16_t DOCK_TRAY    = kThemes[0].dockTray;
uint16_t WEATHER_CARD = 0xFE47;
uint16_t WEATHER_TILE = 0xEAC1;
uint16_t DATE_SKY     = 0xFECD;

void apply(uint8_t idx) {
  idx = (idx != 0) ? 1 : 0;
  s_themeIdx = idx;
  const ThemeDef& t = kThemes[idx];
  BG = t.bg; BAR = t.bar; SURFACE = t.surface; SURFACE_HI = t.surfaceHi;
  BORDER = t.border; SHINE = t.shine; TEXT = t.text; TEXT_DIM = t.textDim;
  ACCENT = t.accent; SEL = t.sel; ACCENT_DIM = t.sel; ON_ACCENT = t.onAccent;
  OK = t.ok; OK_TEXT = t.ok; WARN = t.warn; ERR = t.err;
  VIOLET = t.violet; TEAL = t.teal; PINK = t.pink;
  SKY = t.sky; HILL1 = t.hill1; HILL2 = t.hill2; DOCK_TRAY = t.dockTray;
}
uint8_t current() { return s_themeIdx; }
bool    isDark()  { return s_themeIdx != 0; }
const char* name(uint8_t idx) { return kThemes[idx != 0 ? 1 : 0].name; }
uint16_t appColorByHash(const char* appId) {
  if (!appId || !appId[0]) return kAppPal[1];
  return kAppPal[crc32_buf(appId, strlen(appId)) % 9];
}
}  // namespace Theme

static int16_t advanceOf(const GFXfont* f, unsigned char ch) {
  if (ch < f->first || ch > f->last) return 0;
  return (int16_t)f->glyph[ch - f->first].xAdvance;
}

int16_t ui_clockWidth(const char* s) {
  if (!s) return 0;
  int16_t w = 0;
  for (; *s; s++) w += advanceOf(&BaseOSClock24, (unsigned char)*s);
  return w;
}

void ui_clockCentered(StripCanvas& c, int16_t cx, int16_t y, uint16_t col, const char* s) {
  if (!s || !s[0] || !c.intersects(y - 2, CLOCK24_CAP_H + 8)) return;
  int16_t x = (int16_t)(cx - ui_clockWidth(s) / 2);
  const int16_t base = (int16_t)(y + CLOCK24_CAP_H);
  c.setFont(&BaseOSClock24);
  for (; *s; s++) {
    const unsigned char ch = (unsigned char)*s;
    if (ch < BaseOSClock24.first || ch > BaseOSClock24.last) continue;
    c.drawChar(x, base, ch, col, col, 1);
    x = (int16_t)(x + advanceOf(&BaseOSClock24, ch));
  }
  c.setFont(nullptr);
}

static const GFXfont* fontOf(bool bold) { return bold ? &FreeSansBold9pt7b : &FreeSans9pt7b; }

int16_t ui_labelWidth(const char* s, bool bold, uint8_t size) {
  if (!s) return 0;
  const GFXfont* f = fontOf(bold);
  int16_t w = 0;
  for (; *s; s++) w += advanceOf(f, (unsigned char)*s);
  return (int16_t)(w * size);
}

void ui_label(StripCanvas& c, int16_t x, int16_t y, uint16_t col, const char* s, bool bold, uint8_t size) {
  if (!s || !s[0] || !c.intersects(y - 1, (int16_t)(20 * size))) return;
  const GFXfont* f = fontOf(bold);
  const int16_t base = (int16_t)(y + CAP * size);
  c.setFont(f);
  for (; *s; s++) {
    if (x >= (int16_t)TFT_W) break;
    const unsigned char ch = (unsigned char)*s;
    if (ch < f->first || ch > f->last) continue;
    c.drawChar(x, base, ch, col, col, size);
    x = (int16_t)(x + advanceOf(f, ch) * size);
  }
  c.setFont(nullptr);
}

void ui_labelCentered(StripCanvas& c, int16_t cx, int16_t y, uint16_t col, const char* s, bool bold, uint8_t size) {
  ui_label(c, (int16_t)(cx - ui_labelWidth(s, bold, size) / 2), y, col, s, bold, size);
}

void ui_labelRight(StripCanvas& c, int16_t rx, int16_t y, uint16_t col, const char* s, bool bold, uint8_t size) {
  ui_label(c, (int16_t)(rx - ui_labelWidth(s, bold, size)), y, col, s, bold, size);
}

void ui_fitLabel(const char* src, char* dst, size_t cap, int16_t maxPx, bool bold) {
  if (!dst || cap == 0) return;
  ui_copy(dst, cap, src);
  if (ui_labelWidth(dst, bold, 1) <= maxPx) return;
  const int16_t dots = ui_labelWidth("..", bold, 1);
  size_t len = strlen(dst);
  while (len > 0 && ui_labelWidth(dst, bold, 1) + dots > maxPx) dst[--len] = '\0';
  if (len + 2 < cap) { dst[len] = '.'; dst[len + 1] = '.'; dst[len + 2] = '\0'; }
}

int16_t ui_textWidth(const char* s, uint8_t size) { return s ? (int16_t)(strlen(s) * 6 * size) : 0; }

void ui_text(StripCanvas& c, int16_t x, int16_t y, uint8_t size, uint16_t col, const char* s) {
  if (!s || !s[0] || !c.intersects(y, (int16_t)(8 * size))) return;
  for (; *s; s++, x += (int16_t)(6 * size)) {
    if (x >= (int16_t)TFT_W) break;
    if (x + 6 * size <= 0) continue;
    c.drawChar(x, y, (unsigned char)*s, col, col, size);
  }
}

void ui_textCentered(StripCanvas& c, int16_t cx, int16_t y, uint8_t size, uint16_t col, const char* s) {
  ui_text(c, (int16_t)(cx - ui_textWidth(s, size) / 2), y, size, col, s);
}

void ui_textRight(StripCanvas& c, int16_t rx, int16_t y, uint8_t size, uint16_t col, const char* s) {
  ui_text(c, (int16_t)(rx - ui_textWidth(s, size)), y, size, col, s);
}

void ui_fitText(const char* src, char* dst, size_t cap, uint8_t maxChars) {
  if (!dst || cap == 0) return;
  if (!src) src = "";
  size_t limit = maxChars;
  if (limit > cap - 1) limit = cap - 1;
  const size_t n = strlen(src);
  if (n <= limit) { memcpy(dst, src, n + 1); return; }
  if (limit <= 2) { for (size_t i = 0; i < limit; i++) dst[i] = '.'; dst[limit] = '\0'; return; }
  memcpy(dst, src, limit - 2);
  dst[limit - 2] = '.'; dst[limit - 1] = '.'; dst[limit] = '\0';
}

void ui_fitTail(const char* src, char* dst, size_t cap, uint8_t maxChars) {
  if (!dst || cap == 0) return;
  if (!src) src = "";
  size_t limit = maxChars;
  if (limit > cap - 1) limit = cap - 1;
  const size_t n = strlen(src);
  if (n <= limit) { memcpy(dst, src, n + 1); return; }
  if (limit <= 2) { for (size_t i = 0; i < limit; i++) dst[i] = '.'; dst[limit] = '\0'; return; }
  dst[0] = '.'; dst[1] = '.';
  memcpy(dst + 2, src + (n - (limit - 2)), limit - 2);
  dst[limit] = '\0';
}

void ui_info(StripCanvas& c, int16_t y, const char* text, uint16_t col) {
  if (!text || !c.intersects(y, 8)) return;
  char b[42];
  ui_fitText(text, b, sizeof(b), 36);
  ui_text(c, 8, y, 1, col, b);
}

void ui_kv(StripCanvas& c, int16_t y, const char* key, const char* value, uint16_t valueCol) {
  if (!c.intersects(y - 1, 20)) return;
  ui_text(c, 10, (int16_t)(y + 4), 1, Theme::TEXT_DIM, key);
  char b[40];
  ui_fitLabel(value, b, sizeof(b), 154, false);
  ui_label(c, 78, y, valueCol, b, false, 1);
}

static const uint8_t* glyph24Ptr(UiIcon id) {
  switch (id) {
    case UI_ICON_FILES:     return ICON_FILES;
    case UI_ICON_GPS:       return ICON_GPS;
    case UI_ICON_NOTIF:     return ICON_NOTIF;
    case UI_ICON_QUICK:     return ICON_QUICK;
    case UI_ICON_SETTINGS:  return ICON_SETTINGS;
    case UI_ICON_SYNC:      return ICON_SYNC;
    case UI_ICON_MAP:       return ICON_MAP;
    case UI_ICON_WIFI:      return ICON_WIFI;
    case UI_ICON_STORE:     return ICON_STORE;
    case UI_ICON_WEATHER:   return ICON_WEATHER;
    case UI_ICON_CALC:      return ICON_CALC;
    case UI_ICON_STOPWATCH: return ICON_STOPWATCH;
    case UI_ICON_SNAKE:     return ICON_SNAKE;
    case UI_ICON_SPEEDO:    return ICON_SPEEDO;
    case UI_ICON_TORCH:     return ICON_TORCH;
    case UI_ICON_MOON:      return ICON_MOON;
    case UI_ICON_SILENT:    return ICON_SILENT;
    case UI_ICON_LOCK:      return ICON_LOCK;
    case UI_ICON_TRACK:     return ICON_TRACK;
    case UI_ICON_PLUS:      return ICON_PLUS;
    case UI_ICON_PHONE:     return ICON_PHONE;
    default:                return ICON_APP;
  }
}

void ui_drawGlyph24(StripCanvas& c, UiIcon id, int16_t x, int16_t y, uint16_t col) {
  if (!c.intersects(y, 24)) return;
  c.drawBitmap(x, y, glyph24Ptr(id), 24, 24, col);
}

UiIcon ui_iconForAppId(const char* id) {
  if (!id || !id[0]) return UI_ICON_APP;
  if (strstr(id, "phone") || strcasecmp(id, "builtin:phone") == 0)       return UI_ICON_PHONE;
  if (strstr(id, "map") || strcasecmp(id, "builtin:map") == 0)           return UI_ICON_MAP;
  if (strstr(id, "weather"))                                             return UI_ICON_WEATHER;
  if (strstr(id, "store") || strcasecmp(id, "builtin:store") == 0)       return UI_ICON_STORE;
  if (strstr(id, "settings") || strcasecmp(id, "builtin:settings") == 0) return UI_ICON_SETTINGS;
  if (strstr(id, "files") || strcasecmp(id, "builtin:files") == 0)       return UI_ICON_FILES;
  if (strstr(id, "calc"))                                                return UI_ICON_CALC;
  if (strstr(id, "snake"))                                               return UI_ICON_SNAKE;
  if (strstr(id, "speed"))                                               return UI_ICON_SPEEDO;
  if (strstr(id, "stop") || strstr(id, "timer"))                         return UI_ICON_STOPWATCH;
  return UI_ICON_APP;
}

uint16_t ui_iconColor(UiIcon id, const char* appId) {
  switch (id) {
    case UI_ICON_PHONE:     return kAppPal[0];
    case UI_ICON_MAP:       return kAppPal[1];
    case UI_ICON_WEATHER:   return kAppPal[1];
    case UI_ICON_STORE:     return kAppPal[2];
    case UI_ICON_SETTINGS:  return kAppPal[3];
    case UI_ICON_CALC:      return kAppPal[4];
    case UI_ICON_FILES:     return kAppPal[5];
    case UI_ICON_SNAKE:     return kAppPal[6];
    case UI_ICON_SPEEDO:    return kAppPal[7];
    case UI_ICON_STOPWATCH: return kAppPal[8];
    case UI_ICON_WIFI:      return kAppPal[1];
    case UI_ICON_GPS:       return kAppPal[0];
    case UI_ICON_NOTIF:     return kAppPal[7];
    case UI_ICON_QUICK:     return kAppPal[8];
    default:                return Theme::appColorByHash(appId);
  }
}

void ui_appIcon(StripCanvas& c, UiIcon id, int16_t x, int16_t y, uint8_t sz, char letter, uint16_t overrideBg) {
  if (!c.intersects(y, sz)) return;
  const uint16_t bc = overrideBg ? overrideBg : ui_iconColor(id, nullptr);
  const int16_t r = (sz >= 32) ? 8 : 5;
  c.fillRoundRect(x, y, sz, sz, r, bc);
  if (letter && id == UI_ICON_APP) {
    char ch = letter;
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    const uint8_t s = (sz >= 28) ? 2 : 1;
    c.drawChar((int16_t)(x + (sz - 6 * s) / 2 + 1), (int16_t)(y + (sz - 8 * s) / 2), (unsigned char)ch, 0xFFFF, bc, s);
    return;
  }
  if (sz < 24) return;
  c.drawBitmap((int16_t)(x + (sz - 24) / 2), (int16_t)(y + (sz - 24) / 2), glyph24Ptr(id), 24, 24, 0xFFFF);
}

static void fillCircleClipY(StripCanvas& c, int16_t cx, int16_t cy, int16_t r, int16_t maxY, uint16_t col) {
  int16_t y0 = c.stripTop();
  int16_t y1 = (int16_t)(y0 + STRIP_H);
  if (y1 > maxY) y1 = maxY;
  const int16_t top = (int16_t)(cy - r);
  const int16_t bot = (int16_t)(cy + r + 1);
  if (y0 < top) y0 = top;
  if (y1 > bot) y1 = bot;
  if (y1 <= y0) return;

  const int32_t r2 = (int32_t)r * (int32_t)r;
  for (int16_t y = y0; y < y1; y++) {
    const int32_t dy = (int32_t)y - (int32_t)cy;
    const int32_t rem = r2 - dy * dy;
    if (rem < 0) continue;
    const int16_t dx = (int16_t)sqrtf((float)rem);
    c.drawFastHLine((int16_t)(cx - dx), y, (int16_t)(dx * 2 + 1), col);
  }
}

void ui_drawSkyArtwork(StripCanvas& c) {
  if (!c.intersects(0, 100)) return;
  c.fillRect(0, 0, TFT_W, 100, Theme::SKY);
  fillCircleClipY(c, 52, 162, 80, 100, Theme::HILL1);
  fillCircleClipY(c, 204, 164, 76, 100, Theme::HILL2);
  if (!Theme::isDark()) {
    fillCircleClipY(c, 24, 24, 10, 100, 0xFE47);
  } else {
    fillCircleClipY(c, 24, 22, 9, 100, 0xF7BE);
    fillCircleClipY(c, 29, 19, 8, 100, Theme::SKY);
    static const int16_t kStars[5][2] = {{52, 22}, {78, 36}, {182, 24}, {214, 34}, {198, 52}};
    for (uint8_t i = 0; i < 5; i++) c.fillRect(kStars[i][0], kStars[i][1], 2, 2, 0xF7BE);
  }
}

static void drawBattery12(StripCanvas& c, int16_t x, int16_t y, int8_t pct, uint16_t fg) {
  c.drawRect(x, y, 18, 9, fg);
  c.fillRect((int16_t)(x + 18), (int16_t)(y + 2), 2, 5, fg);
  if (pct < 0) { ui_text(c, (int16_t)(x + 6), (int16_t)(y + 1), 1, fg, "?"); return; }
  uint16_t col = Theme::OK;
  if (pct <= 10) col = Theme::ERR;
  else if (pct <= 20) col = Theme::WARN;
  int16_t w = (int16_t)((14 * pct) / 100);
  if (pct > 0 && w < 2) w = 2;
  if (w > 0) c.fillRect((int16_t)(x + 2), (int16_t)(y + 2), w, 5, col);
}

void ui_statusBar(StripCanvas& c, const char* centerOverride, bool hideTime, bool onSky) {
  if (!c.intersects(0, UI_STATUS_H)) return;
  if (!onSky) {
    c.fillRect(0, 0, TFT_W, UI_STATUS_H, Theme::BAR);
    c.drawFastHLine(0, UI_STATUS_H - 1, TFT_W, Theme::BORDER);
  }
  const uint16_t fg = onSky ? 0xFFFF : Theme::TEXT;
  const uint16_t fgDim = onSky ? 0xDF5F : Theme::TEXT_DIM;

  if (!hideTime) {
    static uint32_t s_clkMin = 0xFFFFFFFFUL;
    static char     s_clkStr[8] = "--:--";
    const time_t t = time(nullptr);
    const uint32_t curMin = (t > 1700000000L) ? (uint32_t)(t / 60) : 0;
    if (curMin != s_clkMin) {
      s_clkMin = curMin;
      if (curMin > 0) { struct tm tmv; localtime_r(&t, &tmv); snprintf(s_clkStr, sizeof(s_clkStr), "%02d:%02d", tmv.tm_hour, tmv.tm_min); }
      else ui_copy(s_clkStr, sizeof(s_clkStr), "--:--");
    }
    ui_text(c, 4, 4, 1, fg, s_clkStr);
  }

  if (centerOverride && centerOverride[0]) {
    char cb[14];
    ui_fitText(centerOverride, cb, sizeof(cb), 12);
    ui_textCentered(c, 102, 4, 1, fgDim, cb);
  } else if (s_statCenter[0]) {
    ui_pill(c, 64, 1, 76, 14, s_statCenter, s_statPillCol ? s_statPillCol : Theme::OK, 0xFFFF);
  } else if (!hideTime && ui_statusUnread > 0) {
    char cb[10];
    snprintf(cb, sizeof(cb), "%u new", (unsigned)ui_statusUnread);
    ui_textCentered(c, 102, 4, 1, Theme::ERR, cb);
  }

  int16_t rx = 236;
  const int8_t pct = gShared.batteryPct;
  rx = (int16_t)(rx - 20);
  drawBattery12(c, rx, 3, pct, fg);
  if (pct >= 0) {
    char pb[6];
    snprintf(pb, sizeof(pb), "%d%%", (int)pct);
    const uint16_t pcol = (pct <= 10) ? Theme::ERR : ((pct <= 20) ? Theme::WARN : fg);
    rx = (int16_t)(rx - 2);
    ui_textRight(c, rx, 4, 1, pcol, pb);
    rx = (int16_t)(rx - ui_textWidth(pb, 1) - 4);
  } else rx = (int16_t)(rx - 4);

#if BASEOS_NET
  if (wifi_enabled()) {
    rx = (int16_t)(rx - 12);
    c.drawBitmap(rx, 2, ICON_WIFI12, 12, 12, wifi_connected() ? fg : fgDim);
    rx = (int16_t)(rx - 4);
  }
#endif
  const uint32_t now = millis();
  if (gps_hasFix(now)) {
    rx = (int16_t)(rx - 12);
    c.drawBitmap(rx, 2, ICON_GPS12_SOLID, 12, 12, fg);
    rx = (int16_t)(rx - 4);
  } else if (gps_receiving(now)) {
    rx = (int16_t)(rx - 12);
    c.drawBitmap(rx, 2, ICON_GPS12_HOLLOW, 12, 12, fgDim);
    rx = (int16_t)(rx - 4);
  }
  if (gpslog_enabled()) {
    rx = (int16_t)(rx - 8);
    c.fillCircle((int16_t)(rx + 4), 7, 3, Theme::ERR);
    rx = (int16_t)(rx - 4);
  }
  if (sys_prefs().mute) {
    rx = (int16_t)(rx - 12);
    c.drawBitmap(rx, 2, ICON_SILENT12, 12, 12, fgDim);
  }
}

void ui_header(StripCanvas& c, const char* title, const char* rightMeta) {
  if (!c.intersects(UI_HEADER_Y, UI_HEADER_H)) return;
  c.fillRect(0, UI_HEADER_Y, TFT_W, UI_HEADER_H, Theme::BG);
  c.drawFastHLine(0, (int16_t)(UI_HEADER_Y + UI_HEADER_H - 1), TFT_W, Theme::BORDER);
  const int16_t rw = (rightMeta && rightMeta[0]) ? ui_textWidth(rightMeta, 1) : 0;
  char tb[28];
  ui_fitLabel(title, tb, sizeof(tb), (int16_t)(220 - rw), true);
  ui_label(c, 8, (int16_t)(UI_HEADER_Y + 5), Theme::TEXT, tb, true);
  if (rw) ui_textRight(c, 232, (int16_t)(UI_HEADER_Y + 8), 1, Theme::TEXT_DIM, rightMeta);
}

void ui_softkeys(StripCanvas& c, const char* left, const char* center, const char* right) {
  if (!c.intersects(UI_SOFTKEY_Y, UI_SOFTKEY_H)) return;
  c.fillRect(0, UI_SOFTKEY_Y, TFT_W, UI_SOFTKEY_H, Theme::BAR);
  c.drawFastHLine(0, UI_SOFTKEY_Y, TFT_W, Theme::BORDER);
  if (left && left[0])     ui_text(c, 8, (int16_t)(UI_SOFTKEY_Y + 4), 1, Theme::TEXT_DIM, left);
  if (center && center[0]) ui_textCentered(c, TFT_W / 2, (int16_t)(UI_SOFTKEY_Y + 4), 1, Theme::ACCENT, center);
  if (right && right[0])   ui_textRight(c, 232, (int16_t)(UI_SOFTKEY_Y + 4), 1, Theme::TEXT_DIM, right);
}

void ui_focusRect(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, int16_t r) {
  if (!c.intersects(y, h)) return;
  c.fillRoundRect(x, y, w, h, r, Theme::ACCENT);
  const int16_t ir = r > 2 ? (int16_t)(r - 2) : 0;
  c.fillRoundRect((int16_t)(x + 2), (int16_t)(y + 2), (int16_t)(w - 4), (int16_t)(h - 4), ir, Theme::SEL);
}

void ui_focusBorderOnly(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t borderCol, uint16_t innerCol) {
  if (!c.intersects(y, h)) return;
  c.fillRoundRect(x, y, w, h, r, borderCol);
  const int16_t ir = r > 2 ? (int16_t)(r - 2) : 0;
  c.fillRoundRect((int16_t)(x + 2), (int16_t)(y + 2), (int16_t)(w - 4), (int16_t)(h - 4), ir, innerCol);
}

void ui_sectionAt(StripCanvas& c, int16_t y, const char* title) {
  if (!c.intersects(y, 16)) return;
  ui_text(c, 12, (int16_t)(y + 5), 1, Theme::TEXT_DIM, title);
}

static void drawRowBox(StripCanvas& c, int16_t y, bool selected) {
  if (selected) ui_focusRect(c, 8, (int16_t)(y + 1), 220, (int16_t)(UI_ROW_H - 2), 8);
  else {
    c.fillRoundRect(8, (int16_t)(y + 1), 220, (int16_t)(UI_ROW_H - 2), 8, Theme::SURFACE);
    c.drawFastHLine(16, (int16_t)(y + UI_ROW_H - 1), 204, Theme::BORDER);
  }
}

void ui_rowAt(StripCanvas& c, int16_t y, const char* label, const char* value, bool selected, uint16_t valueCol, bool chevron) {
  if (!c.intersects(y, UI_ROW_H)) return;
  drawRowBox(c, y, selected);
  int16_t rightX = 222;
  if (chevron) {
    ui_textRight(c, rightX, (int16_t)(y + 12), 1, selected ? Theme::ACCENT : Theme::TEXT_DIM, ">");
    rightX = (int16_t)(rightX - 10);
  }
  const int16_t vw = (value && value[0]) ? ui_textWidth(value, 1) : 0;
  char b[36];
  ui_fitLabel(label, b, sizeof(b), (int16_t)(rightX - 18 - (vw ? vw + 6 : 0)), selected);
  ui_label(c, 16, (int16_t)(y + 9), Theme::TEXT, b, selected);
  if (vw) ui_textRight(c, rightX, (int16_t)(y + 12), 1, selected ? Theme::TEXT : valueCol, value);
}

void ui_row(StripCanvas& c, uint8_t row, const char* label, const char* value, bool selected, uint16_t valueCol) {
  ui_rowAt(c, (int16_t)(UI_LIST_Y + (int16_t)row * UI_ROW_H), label, value, selected, valueCol, false);
}

void ui_rowToggleAt(StripCanvas& c, int16_t y, const char* label, bool on, bool selected) {
  if (!c.intersects(y, UI_ROW_H)) return;
  drawRowBox(c, y, selected);
  char b[32];
  ui_fitLabel(label, b, sizeof(b), 164, selected);
  ui_label(c, 16, (int16_t)(y + 9), Theme::TEXT, b, selected);
  ui_toggle(c, 186, (int16_t)(y + 6), on, selected);
}

void ui_rowRadioAt(StripCanvas& c, int16_t y, const char* label, bool checked, bool selected) {
  if (!c.intersects(y, UI_ROW_H)) return;
  drawRowBox(c, y, selected);
  char b[32];
  ui_fitLabel(label, b, sizeof(b), 178, selected);
  ui_label(c, 16, (int16_t)(y + 9), Theme::TEXT, b, selected);
  const int16_t cx = 212, cy = (int16_t)(y + 16);
  c.drawCircle(cx, cy, 7, checked ? Theme::ACCENT : Theme::TEXT_DIM);
  if (checked) c.fillCircle(cx, cy, 4, Theme::ACCENT);
}

void ui_rowSliderAt(StripCanvas& c, int16_t y, const char* label, uint8_t pct, const char* valText, bool selected) {
  if (!c.intersects(y, UI_ROW_H)) return;
  drawRowBox(c, y, selected);
  char b[24];
  ui_fitLabel(label, b, sizeof(b), 98, selected);
  ui_label(c, 16, (int16_t)(y + 9), Theme::TEXT, b, selected);
  ui_bar(c, 120, (int16_t)(y + 13), 66, 6, pct, Theme::ACCENT);
  if (valText && valText[0]) ui_textRight(c, 222, (int16_t)(y + 12), 1, Theme::TEXT, valText);
}

void ui_scrollbar(StripCanvas& c, int16_t x, int16_t y, int16_t h, int16_t total, int16_t visible, int16_t top) {
  if (total <= visible || visible <= 0 || h <= 0 || !c.intersects(y, h)) return;
  c.fillRect(x, y, 2, h, Theme::BORDER);
  int32_t thumb = ((int32_t)h * visible) / total;
  if (thumb < 10) thumb = 10;
  if (thumb > h) thumb = h;
  const int32_t range = total - visible;
  const int32_t ty = y + (range > 0 ? ((int32_t)(h - thumb) * top) / range : 0);
  c.fillRect(x, (int16_t)ty, 2, (int16_t)thumb, Theme::ACCENT);
}

void ui_card(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, bool selected) {
  if (!c.intersects(y, h)) return;
  if (selected) ui_focusRect(c, x, y, w, h, 8);
  else { c.fillRoundRect(x, y, w, h, 8, Theme::SURFACE); c.drawRoundRect(x, y, w, h, 8, Theme::BORDER); }
}

void ui_pill(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, const char* label, uint16_t fill, uint16_t textCol) {
  if (!c.intersects(y, h)) return;
  c.fillRoundRect(x, y, w, h, (int16_t)(h / 2), fill);
  char b[20];
  ui_fitText(label, b, sizeof(b), (uint8_t)((w - 6) / 6));
  ui_textCentered(c, (int16_t)(x + w / 2), (int16_t)(y + (h - 8) / 2), 1, textCol, b);
}

void ui_toggle(StripCanvas& c, int16_t x, int16_t y, bool on, bool onAccentRow) {
  (void)onAccentRow;
  if (!c.intersects(y, 20)) return;
  c.fillRoundRect(x, y, 36, 20, 10, on ? Theme::ACCENT : Theme::BORDER);
  c.fillCircle((int16_t)(on ? x + 26 : x + 10), (int16_t)(y + 10), 7, 0xFFFF);
}

void ui_signal(StripCanvas& c, int16_t x, int16_t y, int rssi, uint16_t col, uint16_t dimCol) {
  if (!c.intersects(y, 10)) return;
  const int lvl = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : rssi >= -85 ? 1 : 0;
  for (int i = 0; i < 4; i++) {
    const int h = 3 + i * 2;
    c.fillRect(x + i * 4, y + 10 - h, 3, h, i < lvl ? col : dimCol);
  }
}

void ui_bar(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, uint8_t pct, uint16_t fill) {
  if (!c.intersects(y, h)) return;
  c.fillRoundRect(x, y, w, h, (int16_t)(h / 2), Theme::BORDER);
  int16_t fw = (int16_t)(((int32_t)w * (pct > 100 ? 100 : pct)) / 100);
  if (pct > 0 && fw < h) fw = h;
  if (fw > 0) c.fillRoundRect(x, y, fw, h, (int16_t)(h / 2), fill);
}

static char      s_toast[44];
static uint16_t  s_toastCol = 0xFFFF;
static uint32_t  s_toastEnd = 0;
static bool      s_toastOn = false;
static NavTarget s_toastAct = NAV_NONE;

void ui_toast(const char* msg, uint16_t color, uint32_t ms, NavTarget onAction) {
  ui_copy(s_toast, sizeof(s_toast), msg);
  s_toastCol = color;
  s_toastEnd = millis() + ms;
  s_toastAct = onAction;
  s_toastOn = true;
}
bool      ui_toastActive()  { return s_toastOn; }
NavTarget ui_toastAction()  { return s_toastOn ? s_toastAct : NAV_NONE; }
void      ui_toastDismiss() { s_toastOn = false; s_toastAct = NAV_NONE; }
bool ui_toastTick(uint32_t now) {
  if (s_toastOn && (int32_t)(now - s_toastEnd) >= 0) { s_toastOn = false; s_toastAct = NAV_NONE; return true; }
  return false;
}
void ui_toastDraw(StripCanvas& c) {
  if (!s_toastOn || !c.intersects(20, 32)) return;
  const uint16_t bg = Theme::isDark() ? Theme::SURFACE_HI : Theme::TEXT;
  const uint16_t fg = Theme::isDark() ? Theme::TEXT : 0xFFFF;
  c.fillRoundRect(8, 20, 224, 32, 8, bg);
  c.drawRoundRect(8, 20, 224, 32, 8, Theme::ACCENT);
  c.fillCircle(22, 36, 4, s_toastCol);
  char b[36];
  ui_fitLabel(s_toast, b, sizeof(b), 192, false);
  ui_label(c, 34, 29, fg, b);
}

void ui_confirmOpen(UiConfirm& d, const char* title, const char* line1, const char* line2,
                    const char* yes, const char* no, bool danger) {
  d.active = true; d.danger = danger; d.sel = 0;
  ui_copy(d.title, sizeof(d.title), title);
  ui_copy(d.line1, sizeof(d.line1), line1);
  ui_copy(d.line2, sizeof(d.line2), line2);
  ui_copy(d.yes, sizeof(d.yes), yes);
  ui_copy(d.no, sizeof(d.no), no);
}
uint8_t ui_confirmHandle(UiConfirm& d, uint32_t jp) {
  if (!d.active) return 0;
  if (jp & KEY_LEFT)  d.sel = 0;
  if (jp & KEY_RIGHT) d.sel = 1;
  if (jp & (KEY_BACK | KEY_HOME)) { d.active = false; return 2; }
  if (jp & (KEY_SELECT | KEY_ACTION)) { d.active = false; return d.sel == 1 ? 1 : 2; }
  return 0;
}
void ui_confirmDraw(StripCanvas& c, const UiConfirm& d) {
  if (!d.active) return;
  c.fillScreen(Theme::BG);
  ui_statusBar(c, nullptr);
  if (c.intersects(64, 112)) {
    c.fillRoundRect(16, 64, 208, 112, 12, Theme::SURFACE);
    c.drawRoundRect(16, 64, 208, 112, 12, d.danger ? Theme::ERR : Theme::BORDER);
  }
  ui_labelCentered(c, TFT_W / 2, 74, d.danger ? Theme::ERR : Theme::TEXT, d.title, true);
  char b[40];
  ui_fitText(d.line1, b, sizeof(b), 32);
  ui_textCentered(c, TFT_W / 2, 98, 1, Theme::TEXT, b);
  ui_fitText(d.line2, b, sizeof(b), 32);
  ui_textCentered(c, TFT_W / 2, 110, 1, Theme::TEXT_DIM, b);
  const int16_t y = 136;
  if (c.intersects(y, 28)) {
    if (d.sel == 0) ui_focusRect(c, 26, y, 88, 28, 8);
    else { c.fillRoundRect(26, y, 88, 28, 8, Theme::BG); c.drawRoundRect(26, y, 88, 28, 8, Theme::BORDER); }
    ui_labelCentered(c, 70, (int16_t)(y + 7), Theme::TEXT, d.no, d.sel == 0);
    if (d.sel == 1) {
      const uint16_t ybg = d.danger ? Theme::ERR : Theme::ACCENT;
      ui_focusBorderOnly(c, 126, y, 88, 28, 8, Theme::TEXT, ybg);
      ui_labelCentered(c, 170, (int16_t)(y + 7), d.danger ? 0xFFFF : Theme::ON_ACCENT, d.yes, true);
    } else {
      c.fillRoundRect(126, y, 88, 28, 8, Theme::BG);
      c.drawRoundRect(126, y, 88, 28, 8, Theme::BORDER);
      ui_labelCentered(c, 170, (int16_t)(y + 7), d.danger ? Theme::ERR : Theme::TEXT, d.yes, false);
    }
  }
}

void ui_menuClear(UiMenu& m) { m.active = false; m.count = 0; m.sel = 0; }
void ui_menuAdd(UiMenu& m, uint8_t id, const char* label) {
  if (m.count >= 8) return;
  m.id[m.count] = id;
  ui_copy(m.label[m.count], sizeof(m.label[0]), label);
  m.count++;
}
void ui_menuOpen(UiMenu& m) { m.active = m.count > 0; m.sel = 0; }
int8_t ui_menuHandle(UiMenu& m, uint32_t jp) {
  if (!m.active) return -1;
  if (jp & KEY_STAR) { m.active = false; return -3; }
  if ((jp & KEY_DOWN) && m.sel + 1 < m.count) m.sel++;
  if ((jp & KEY_UP) && m.sel > 0) m.sel--;
  if (jp & (KEY_BACK | KEY_MENU | KEY_HOME)) { m.active = false; return -1; }
  if (jp & (KEY_SELECT | KEY_ACTION)) { m.active = false; return (int8_t)m.id[m.sel]; }
  return -2;
}
void ui_menuDraw(StripCanvas& c, const UiMenu& m) {
  if (!m.active) return;
  const int16_t rh = 26;
  const int16_t h = (int16_t)(m.count * rh + 12);
  int16_t y = (int16_t)(UI_SOFTKEY_Y - h - 4);
  if (y < UI_STATUS_H + 4) y = (int16_t)(UI_STATUS_H + 4);
  if (!c.intersects(y, h)) return;
  c.fillRoundRect(12, y, 216, h, 12, Theme::SURFACE);
  c.drawRoundRect(12, y, 216, h, 12, Theme::ACCENT);
  for (uint8_t i = 0; i < m.count; i++) {
    const int16_t ry = (int16_t)(y + 6 + (int16_t)i * rh);
    if (i == m.sel) ui_focusRect(c, 18, ry, 204, (int16_t)(rh - 2), 8);
    ui_label(c, 28, (int16_t)(ry + 5), Theme::TEXT, m.label[i], i == m.sel);
  }
}

void ui_progressDraw(StripCanvas& c, const char* title, const char* msg, int8_t pct) {
  c.fillScreen(Theme::BG);
  if (c.intersects(64, 112)) {
    c.fillRoundRect(16, 64, 208, 112, 12, Theme::SURFACE);
    c.drawRoundRect(16, 64, 208, 112, 12, Theme::BORDER);
  }
  ui_labelCentered(c, TFT_W / 2, 78, Theme::TEXT, title, true);
  char b[40];
  ui_fitText(msg, b, sizeof(b), 32);
  ui_textCentered(c, TFT_W / 2, 106, 1, Theme::TEXT_DIM, b);
  const int16_t bx = 28, by = 128, bw = 184, bh = 8;
  if (pct >= 0) {
    ui_bar(c, bx, by, bw, bh, (uint8_t)(pct > 100 ? 100 : pct), Theme::ACCENT);
    char p[8]; snprintf(p, sizeof(p), "%d%%", (int)pct);
    ui_textCentered(c, TFT_W / 2, 148, 1, Theme::TEXT_DIM, p);
  } else if (c.intersects(by, bh)) {
    c.fillRoundRect(bx, by, bw, bh, 4, Theme::BORDER);
    c.fillRoundRect((int16_t)(bx + 40), by, 80, bh, 4, Theme::ACCENT);
  }
}

void ui_bootSplash(StripCanvas& c, const char* subtitle) {
  c.fillScreen(Theme::BG);
  ui_drawSkyArtwork(c);
  ui_labelCentered(c, TFT_W / 2, 42, 0xFFFF, "BaseOS", true, 1);
  ui_textCentered(c, TFT_W / 2, 68, 1, Theme::DATE_SKY, "v" BASEOS_VERSION_STR);
  if (subtitle && subtitle[0]) ui_textCentered(c, TFT_W / 2, 140, 1, Theme::TEXT_DIM, subtitle);
  if (c.intersects(164, 8)) {
    c.fillRoundRect(48, 164, 144, 6, 3, Theme::BORDER);
    c.fillRoundRect(68, 164, 80, 6, 3, Theme::ACCENT);
  }
}

static void fmtUnits(char* out, size_t cap, uint64_t bytes, uint64_t total, bool storage) {
  const uint64_t KB = 1024ULL, MB = 1048576ULL, GB = 1073741824ULL;
  if (storage) {
    if (total >= GB) { const uint32_t t = (uint32_t)((bytes * 10ULL + GB / 2) / GB); snprintf(out, cap, "%u.%u GB", (unsigned)(t / 10), (unsigned)(t % 10)); }
    else snprintf(out, cap, "%u MB", (unsigned)((bytes + MB / 2) / MB));
  } else if (total >= MB) {
    const uint32_t t = (uint32_t)((bytes * 10ULL + MB / 2) / MB); snprintf(out, cap, "%u.%u MB", (unsigned)(t / 10), (unsigned)(t % 10));
  } else {
    snprintf(out, cap, "%u KB", (unsigned)((bytes + KB / 2) / KB));
  }
}
void ui_fmtMem(char* out, size_t cap, uint64_t bytes, uint64_t total) { fmtUnits(out, cap, bytes, total, false); }
void ui_fmtStorage(char* out, size_t cap, uint64_t bytes, uint64_t total) { fmtUnits(out, cap, bytes, total, true); }

uint16_t ui_avatarColor(const char* stableId) {
  if (!stableId || !stableId[0]) return kAppPal[0];
  uint32_t h = 2166136261UL;
  for (const char* p = stableId; *p; p++) h = (h ^ (uint8_t)*p) * 16777619UL;
  return kAppPal[h % 9];
}
