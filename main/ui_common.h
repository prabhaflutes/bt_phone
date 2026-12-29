#pragma once
#include <Arduino.h>
#include <string.h>
#include "baseos_config.h"
#include "display_strip.h"

constexpr int16_t UI_STATUS_H  = 16;
constexpr int16_t UI_SOFTKEY_H = 16;
constexpr int16_t UI_SOFTKEY_Y = (int16_t)TFT_H - UI_SOFTKEY_H;     // 224
constexpr int16_t UI_HEADER_Y  = 16;
constexpr int16_t UI_HEADER_H  = 24;
constexpr int16_t UI_CONTENT_Y = 40;
constexpr int16_t UI_ROW_H     = 32;
constexpr int16_t UI_LIST_Y    = UI_CONTENT_Y;
constexpr uint8_t UI_LIST_ROWS = 5;

static inline void ui_copy(char* dst, size_t cap, const char* src) {
  if (!dst || cap == 0) return;
  size_t i = 0;
  if (src) {
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
  }
  dst[i] = '\0';
}

enum NavTarget : uint8_t {
  NAV_NONE = 0,
  NAV_HOME,
  NAV_DRAWER,
  NAV_DRAWER_PICK,
  NAV_CONTROL,
  NAV_NOTIF,
  NAV_PHONE,
  NAV_MEMOS,
  NAV_TOOLS,
  NAV_SOS,
  NAV_MAP,
  NAV_STORE,
  NAV_FILES,
  NAV_SETTINGS,
  NAV_WIFI,
  NAV_GPS,
  NAV_QUICK,
  NAV_LAUNCH_APP,
  NAV_RUN_BAPP
};

constexpr size_t NAV_PATH_MAX = 64;

struct NavRequest {
  NavTarget target;
  char      path[NAV_PATH_MAX];
  bool      force;
  uint8_t   param;
};

extern uint8_t ui_statusUnread;

enum UiIcon : uint8_t {
  UI_ICON_FILES = 0,
  UI_ICON_GPS,
  UI_ICON_NOTIF,
  UI_ICON_QUICK,
  UI_ICON_SETTINGS,
  UI_ICON_APP,
  UI_ICON_SYNC,
  UI_ICON_MAP,
  UI_ICON_WIFI,
  UI_ICON_STORE,
  UI_ICON_WEATHER,
  UI_ICON_CALC,
  UI_ICON_STOPWATCH,
  UI_ICON_SNAKE,
  UI_ICON_SPEEDO,
  UI_ICON_TORCH,
  UI_ICON_MOON,
  UI_ICON_SILENT,
  UI_ICON_LOCK,
  UI_ICON_TRACK,
  UI_ICON_PLUS,
  UI_ICON_PHONE,
  UI_ICON_SDAPP = UI_ICON_APP
};

uint16_t ui_iconColor(UiIcon id, const char* appId = nullptr);
UiIcon   ui_iconForAppId(const char* appId);
void     ui_appIcon(StripCanvas& c, UiIcon id, int16_t x, int16_t y, uint8_t sz, char letter = 0, uint16_t overrideBg = 0);
void     ui_drawGlyph24(StripCanvas& c, UiIcon id, int16_t x, int16_t y, uint16_t col);
void     ui_setStatusCenter(const char* text, uint16_t pillCol);
uint16_t ui_avatarColor(const char* stableId);

int16_t ui_clockWidth(const char* s);
void    ui_clockCentered(StripCanvas& c, int16_t cx, int16_t y, uint16_t col, const char* s);

int16_t ui_labelWidth(const char* s, bool bold = false, uint8_t size = 1);
void    ui_label(StripCanvas& c, int16_t x, int16_t y, uint16_t col, const char* s, bool bold = false, uint8_t size = 1);
void    ui_labelCentered(StripCanvas& c, int16_t cx, int16_t y, uint16_t col, const char* s, bool bold = false, uint8_t size = 1);
void    ui_labelRight(StripCanvas& c, int16_t rx, int16_t y, uint16_t col, const char* s, bool bold = false, uint8_t size = 1);
void    ui_fitLabel(const char* src, char* dst, size_t cap, int16_t maxPx, bool bold = false);

int16_t ui_textWidth(const char* s, uint8_t size);
void    ui_text(StripCanvas& c, int16_t x, int16_t y, uint8_t size, uint16_t col, const char* s);
void    ui_textCentered(StripCanvas& c, int16_t cx, int16_t y, uint8_t size, uint16_t col, const char* s);
void    ui_textRight(StripCanvas& c, int16_t rx, int16_t y, uint8_t size, uint16_t col, const char* s);
void    ui_fitText(const char* src, char* dst, size_t cap, uint8_t maxChars);
void    ui_fitTail(const char* src, char* dst, size_t cap, uint8_t maxChars);

void ui_info(StripCanvas& c, int16_t y, const char* text, uint16_t col = Theme::TEXT_DIM);
void ui_kv(StripCanvas& c, int16_t y, const char* key, const char* value, uint16_t valueCol = Theme::TEXT);

void ui_statusBar(StripCanvas& c, const char* centerOverride = nullptr, bool hideTime = false, bool onSky = false);
void ui_header(StripCanvas& c, const char* title, const char* rightMeta = nullptr);
void ui_softkeys(StripCanvas& c, const char* left, const char* center, const char* right);

void ui_focusRect(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, int16_t r);
void ui_focusBorderOnly(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t borderCol, uint16_t innerCol);
void ui_drawSkyArtwork(StripCanvas& c);

void ui_row(StripCanvas& c, uint8_t row, const char* label, const char* value, bool selected, uint16_t valueCol = Theme::TEXT_DIM);
void ui_rowAt(StripCanvas& c, int16_t y, const char* label, const char* value, bool selected, uint16_t valueCol = Theme::TEXT_DIM, bool chevron = false);
void ui_rowToggleAt(StripCanvas& c, int16_t y, const char* label, bool on, bool selected);
void ui_rowRadioAt(StripCanvas& c, int16_t y, const char* label, bool checked, bool selected);
void ui_rowSliderAt(StripCanvas& c, int16_t y, const char* label, uint8_t pct, const char* valText, bool selected);
void ui_sectionAt(StripCanvas& c, int16_t y, const char* title);

void ui_scrollbar(StripCanvas& c, int16_t x, int16_t y, int16_t h, int16_t total, int16_t visible, int16_t top);
void ui_card(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, bool selected);
void ui_pill(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, const char* label, uint16_t fill, uint16_t textCol);
void ui_toggle(StripCanvas& c, int16_t x, int16_t y, bool on, bool onAccentRow = false);
void ui_signal(StripCanvas& c, int16_t x, int16_t y, int rssi, uint16_t col, uint16_t dimCol);
void ui_bar(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h, uint8_t pct, uint16_t fill);

void      ui_toast(const char* msg, uint16_t color = Theme::TEXT, uint32_t ms = NOTIF_TOAST_MS, NavTarget onAction = NAV_NONE);
bool      ui_toastTick(uint32_t now);
bool      ui_toastActive();
NavTarget ui_toastAction();
void      ui_toastDismiss();
void      ui_toastDraw(StripCanvas& c);

struct UiConfirm {
  bool    active;
  bool    danger;
  uint8_t sel;
  char    title[24];
  char    line1[44];
  char    line2[44];
  char    yes[14];
  char    no[14];
};
void    ui_confirmOpen(UiConfirm& d, const char* title, const char* line1, const char* line2,
                       const char* yes, const char* no, bool danger);
uint8_t ui_confirmHandle(UiConfirm& d, uint32_t justPressed);
void    ui_confirmDraw(StripCanvas& c, const UiConfirm& d);

struct UiMenu {
  bool    active;
  uint8_t count;
  uint8_t sel;
  uint8_t id[8];
  char    label[8][22];
};
void   ui_menuClear(UiMenu& m);
void   ui_menuAdd(UiMenu& m, uint8_t id, const char* label);
void   ui_menuOpen(UiMenu& m);
int8_t ui_menuHandle(UiMenu& m, uint32_t justPressed);
void   ui_menuDraw(StripCanvas& c, const UiMenu& m);

void ui_progressDraw(StripCanvas& c, const char* title, const char* msg, int8_t pct);
void ui_bootSplash(StripCanvas& c, const char* subtitle);

void ui_fmtMem(char* out, size_t cap, uint64_t bytes, uint64_t total);
void ui_fmtStorage(char* out, size_t cap, uint64_t bytes, uint64_t total);
