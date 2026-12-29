#include <Preferences.h>
#include <time.h>
#include "notify.h"
#include "sys_ctrl.h"

struct Notif {
  char      title[24];
  char      body[40];
  uint8_t   level;
  bool      read;
  uint32_t  ms;
  time_t    ts;
  NavTarget action;
};

static Notif     s_n[NOTIF_MAX];
static uint8_t   s_count = 0;
static bool      s_dirty = false;
static bool      s_quiet = false;
static uint8_t   s_sel = 0, s_top = 0;
static bool      s_detail = false;
static UiMenu    s_menu;
static UiConfirm s_conf;

static constexpr uint8_t VIS_ROWS = 4;
static constexpr int16_t ROW_H    = 46;

static uint16_t levelColor(uint8_t l) {
  switch (l) { case NL_OK: return Theme::OK; case NL_WARN: return Theme::WARN; case NL_ERR: return Theme::ERR; default: return Theme::ACCENT; }
}
static void syncStatus() { ui_statusUnread = notify_unread(); }
void notify_setBootQuiet(bool quiet) { s_quiet = quiet; }

void notify_push(const char* title, const char* body, uint8_t level, NavTarget onAction) {
  if (!title || !title[0] || s_quiet) return;
  if (!body) body = "";
  if (s_count > 0 && strncmp(s_n[0].title, title, sizeof(s_n[0].title) - 1) == 0 &&
      strncmp(s_n[0].body, body, sizeof(s_n[0].body) - 1) == 0) return;
  for (int i = NOTIF_MAX - 1; i > 0; i--) s_n[i] = s_n[i - 1];
  Notif& n = s_n[0];
  ui_copy(n.title, sizeof(n.title), title);
  ui_copy(n.body, sizeof(n.body), body);
  n.level = level; n.read = false; n.ms = millis();
  const time_t t = time(nullptr);
  n.ts = (t > 1700000000L) ? t : 0;
  n.action = onAction;
  if (s_count < NOTIF_MAX) s_count++;
  s_dirty = true;
  syncStatus();
  ui_toast(title, levelColor(level), NOTIF_TOAST_MS, onAction == NAV_NONE ? NAV_NOTIF : onAction);
}

uint8_t notify_unread() { uint8_t u = 0; for (uint8_t i = 0; i < s_count; i++) if (!s_n[i].read) u++; return u; }
uint8_t notify_count()  { return s_count; }
bool notify_takeDirty() { const bool d = s_dirty; s_dirty = false; return d; }
void notify_clear()     { s_count = 0; s_sel = s_top = 0; s_detail = false; s_dirty = true; syncStatus(); }

static void dismissIdx(uint8_t idx) {
  if (idx >= s_count) return;
  for (uint8_t i = idx; i + 1 < s_count; i++) s_n[i] = s_n[i + 1];
  s_count--;
  if (s_sel >= s_count && s_count > 0) s_sel = (uint8_t)(s_count - 1);
  if (s_sel < s_top) s_top = s_sel;
  if (s_count == 0) s_detail = false;
  s_dirty = true;
  syncStatus();
}

void notify_loadPending() {
  Preferences p;
  if (!p.begin("baseos", false)) return;
  uint8_t buf[1 + 4 * 65];
  const size_t n = p.getBytes("nq", buf, sizeof(buf));
  if (n >= 1) {
    const uint8_t cnt = buf[0] > 4 ? 4 : buf[0];
    for (uint8_t i = 0; i < cnt && (size_t)(1 + (i + 1) * 65) <= n; i++) {
      const uint8_t* e = buf + 1 + i * 65;
      char title[24], body[40];
      memcpy(title, e + 1, 24); memcpy(body, e + 25, 40);
      title[23] = '\0'; body[39] = '\0';
      notify_push(title, body, e[0] > NL_ERR ? (uint8_t)NL_INFO : e[0]);
    }
    p.remove("nq");
  }
  p.end();
}

void notify_enter() {
  for (uint8_t i = 0; i < s_count; i++) s_n[i].read = true;
  s_sel = s_top = 0; s_detail = false; s_conf.active = false; ui_menuClear(s_menu);
  s_dirty = true; syncStatus();
}

static void fmtAge(const Notif& n, char* out, size_t cap) {
  uint32_t sec = (uint32_t)((millis() - n.ms) / 1000UL);
  if (sec < 60) snprintf(out, cap, "now");
  else if (sec < 3600) snprintf(out, cap, "%lum", (unsigned long)(sec / 60));
  else snprintf(out, cap, "%luh", (unsigned long)(sec / 3600));
}

bool notify_update(uint32_t jp, uint32_t jpr, NavRequest& nav) {
  if (s_conf.active) {
    if (ui_confirmHandle(s_conf, jp) == 1) { notify_clear(); ui_toast("Cleared", Theme::TEXT_DIM, 1500); }
    return jp != 0;
  }
  if (s_menu.active) {
    const int8_t r = ui_menuHandle(s_menu, jp);
    if (r == -3) { sys_lock(); return true; }
    if (r == -2) return jp != 0;
    if (r == 1) ui_confirmOpen(s_conf, "Clear all?", "Remove all notifications", "from the inbox?", "CLEAR", "CANCEL", true);
    else if (r == 2 && s_count > 0) dismissIdx(s_sel);
    return true;
  }
  if (s_detail) {
    if (jp & KEY_BACK) { s_detail = false; return true; }
    if ((jp & KEY_RIGHT) && s_count > 0) { dismissIdx(s_sel); s_detail = false; return true; }
    if ((jp & (KEY_SELECT | KEY_ACTION)) && s_count > 0) {
      if (s_n[s_sel].action != NAV_NONE && s_n[s_sel].action != NAV_NOTIF) nav.target = s_n[s_sel].action;
      else s_detail = false;
      return true;
    }
    return false;
  }
  bool dirty = false;
  if (s_count > 0) {
    if ((jpr & KEY_DOWN) && s_sel + 1 < s_count) { s_sel++; dirty = true; }
    if ((jpr & KEY_UP) && s_sel > 0)             { s_sel--; dirty = true; }
    if (s_sel < s_top) s_top = s_sel;
    if (s_sel >= s_top + VIS_ROWS) s_top = (uint8_t)(s_sel - VIS_ROWS + 1);
    if (jp & (KEY_SELECT | KEY_ACTION)) { s_detail = true; dirty = true; }
    if (jp & KEY_RIGHT) { dismissIdx(s_sel); dirty = true; }
    if (jp & KEY_MENU) {
      ui_menuClear(s_menu);
      ui_menuAdd(s_menu, 2, "Dismiss");
      ui_menuAdd(s_menu, 1, "Clear all");
      ui_menuOpen(s_menu);
      dirty = true;
    }
  }
  if (jp & (KEY_BACK | KEY_HOME)) { nav.target = NAV_HOME; dirty = true; }
  return dirty;
}

void notify_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  if (s_conf.active) { ui_confirmDraw(c, s_conf); ui_softkeys(c, "", "OK", "Back"); return; }
  ui_statusBar(c, nullptr);
  char meta[16] = "";
  if (s_count > 0) snprintf(meta, sizeof(meta), "%u / %u", (unsigned)s_count, (unsigned)NOTIF_MAX);
  ui_header(c, "Notifications", meta);
  if (s_count == 0) {
    ui_labelCentered(c, TFT_W / 2, 112, Theme::TEXT_DIM, "No notifications", false);
    ui_softkeys(c, "", "", "Back");
    return;
  }
  if (s_detail) {
    const Notif& cur = s_n[s_sel];
    if (c.intersects(48, 152)) {
      c.fillRoundRect(8, 48, 224, 152, 8, Theme::SURFACE);
      c.drawRoundRect(8, 48, 224, 152, 8, Theme::BORDER);
      c.fillCircle(24, 66, 6, levelColor(cur.level));
    }
    char age[10]; fmtAge(cur, age, sizeof(age));
    ui_label(c, 38, 59, Theme::TEXT, cur.title, true);
    ui_textRight(c, 222, 62, 1, Theme::TEXT_DIM, age);
    c.drawFastHLine(16, 82, 208, Theme::BORDER);
    char l1[34], l2[34]; ui_copy(l1, sizeof(l1), cur.body);
    if (strlen(cur.body) > 32) { l1[32] = '\0'; ui_copy(l2, sizeof(l2), cur.body + 32); } else l2[0] = '\0';
    ui_text(c, 16, 94, 1, Theme::TEXT, l1[0] ? l1 : "No details");
    if (l2[0]) ui_text(c, 16, 108, 1, Theme::TEXT, l2);
    ui_text(c, 16, 178, 1, Theme::TEXT_DIM, "RIGHT: Dismiss");
    ui_softkeys(c, "", "OK", "Back");
    return;
  }
  for (uint8_t i = 0; i < VIS_ROWS; i++) {
    const uint8_t idx = (uint8_t)(s_top + i);
    if (idx >= s_count) break;
    const Notif& n = s_n[idx];
    const int16_t y = (int16_t)(40 + i * ROW_H);
    if (!c.intersects(y, ROW_H)) continue;
    if (idx == s_sel) ui_focusRect(c, 8, (int16_t)(y + 2), 220, (int16_t)(ROW_H - 4), 8);
    else { c.fillRoundRect(8, (int16_t)(y + 2), 220, (int16_t)(ROW_H - 4), 8, Theme::SURFACE); c.drawRoundRect(8, (int16_t)(y + 2), 220, (int16_t)(ROW_H - 4), 8, Theme::BORDER); }
    c.fillCircle(22, (int16_t)(y + 16), 6, levelColor(n.level));
    char age[10]; fmtAge(n, age, sizeof(age));
    const int16_t aw = ui_textWidth(age, 1);
    char tb[24]; ui_fitLabel(n.title, tb, sizeof(tb), (int16_t)(180 - aw), true);
    ui_label(c, 34, (int16_t)(y + 8), Theme::TEXT, tb, true);
    ui_textRight(c, 220, (int16_t)(y + 11), 1, Theme::TEXT_DIM, age);
    char bb[34]; ui_fitText(n.body[0] ? n.body : "-", bb, sizeof(bb), 30);
    ui_text(c, 34, (int16_t)(y + 29), 1, Theme::TEXT_DIM, bb);
  }
  ui_scrollbar(c, 234, 42, VIS_ROWS * ROW_H - 4, s_count, VIS_ROWS, s_top);
  ui_softkeys(c, "Options", "Open", "Back");
  if (s_menu.active) ui_menuDraw(c, s_menu);
}
