#include <time.h>
#include "app_gps.h"
#include "gps_nmea.h"
#include "gps_logger.h"
#include "time_sync.h"

enum GpsView : uint8_t { GV_STATUS, GV_SETTIME };
enum TimeField : uint8_t { TF_DAY, TF_MONTH, TF_YEAR, TF_HOUR, TF_MIN, TF_COUNT };

static GpsView  s_view = GV_STATUS;
static char     s_parent[18] = "Location";
static int16_t  s_tf[TF_COUNT];
static int8_t   s_tsel = 0;
static uint8_t  s_typed = 0;
static uint32_t s_lastTick = 0;

void gpsui_enterStatus(const char* parentName) { s_view = GV_STATUS; ui_copy(s_parent, sizeof(s_parent), parentName ? parentName : "Location"); s_lastTick = millis(); }
void gpsui_enterSetTime() {
  time_t t = time(nullptr); struct tm tmv;
  if (time_isValid()) { localtime_r(&t, &tmv); s_tf[0]=tmv.tm_mday; s_tf[1]=tmv.tm_mon+1; s_tf[2]=tmv.tm_year+1900; s_tf[3]=tmv.tm_hour; s_tf[4]=tmv.tm_min; }
  else { s_tf[0]=25; s_tf[1]=12; s_tf[2]=2026; s_tf[3]=12; s_tf[4]=0; }
  s_tsel = 0; s_typed = 0; s_view = GV_SETTIME;
}
bool gpsui_tick(uint32_t now) { (void)now; if (s_view != GV_STATUS) return false; if ((uint32_t)(millis() - s_lastTick) >= 1000) { s_lastTick = millis(); return true; } return false; }

static int16_t fieldMin(uint8_t f) { return (f == TF_DAY || f == TF_MONTH) ? 1 : (f == TF_YEAR ? 2024 : 0); }
static int16_t fieldMax(uint8_t f) { return f == TF_DAY ? 31 : f == TF_MONTH ? 12 : f == TF_YEAR ? 2099 : f == TF_HOUR ? 23 : 59; }
static uint8_t fieldDigits(uint8_t f) { return f == TF_YEAR ? 4 : 2; }
static uint8_t daysIn(int m, int y) {
  static const uint8_t d[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return d[(m < 1 || m > 12) ? 0 : m - 1];
}

static uint8_t updateSetTime(uint32_t jp, uint32_t jpr) {
  if (jp & KEY_BACK) return 2;
  bool dirty = false;
  if (jp & KEY_LEFT)  { s_tsel = (int8_t)((s_tsel + TF_COUNT - 1) % TF_COUNT); s_typed = 0; dirty = true; }
  if (jp & KEY_RIGHT) { s_tsel = (int8_t)((s_tsel + 1) % TF_COUNT); s_typed = 0; dirty = true; }
  const int dir = ((jpr & KEY_UP) ? 1 : 0) - ((jpr & KEY_DOWN) ? 1 : 0);
  if (dir) {
    int v = s_tf[s_tsel] + dir;
    if (v > fieldMax((uint8_t)s_tsel)) v = fieldMin((uint8_t)s_tsel);
    if (v < fieldMin((uint8_t)s_tsel)) v = fieldMax((uint8_t)s_tsel);
    s_tf[s_tsel] = (int16_t)v; s_typed = 0; dirty = true;
  }
  static const uint32_t DK[10] = {KEY_0, KEY_T9_1, KEY_T9_2, KEY_T9_3, KEY_T9_4, KEY_T9_5, KEY_T9_6, KEY_T9_7, KEY_T9_8, KEY_T9_9};
  for (uint8_t d = 0; d < 10; d++) {
    if (!(jp & DK[d])) continue;
    int v = (s_typed == 0) ? d : s_tf[s_tsel] * 10 + d;
    if (v > fieldMax((uint8_t)s_tsel)) v = d;
    s_tf[s_tsel] = (int16_t)v; s_typed++;
    if (s_typed >= fieldDigits((uint8_t)s_tsel)) { s_typed = 0; if (s_tsel < TF_COUNT - 1) s_tsel++; }
    dirty = true;
  }
  if (jp & (KEY_SELECT | KEY_ACTION)) {
    const int y = s_tf[TF_YEAR], m = s_tf[TF_MONTH], d = s_tf[TF_DAY];
    if (y < fieldMin(TF_YEAR) || m < 1 || m > 12 || d < 1 || d > daysIn(m, y)) { ui_toast("Invalid date", Theme::ERR, 2000); return 1; }
    struct tm tmv; memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = y - 1900; tmv.tm_mon = m - 1; tmv.tm_mday = d; tmv.tm_hour = s_tf[TF_HOUR]; tmv.tm_min = s_tf[TF_MIN];
    time_setManual(mktime(&tmv)); ui_toast("Time set", Theme::OK, 1800); return 2;
  }
  return dirty ? 1 : 0;
}

uint8_t gpsui_update(uint32_t jp, uint32_t jpr) {
  if (s_view == GV_SETTIME) return updateSetTime(jp, jpr);
  if (jp & (KEY_BACK | KEY_LEFT)) return 2;
  if (jp & (KEY_SELECT | KEY_ACTION)) { gpslog_setEnabled(!gpslog_enabled()); return 1; }
  return 0;
}

static void fmtDeg(char* out, size_t cap, int32_t e7, char pos, char neg) {
  const int64_t a = e7 < 0 ? -(int64_t)e7 : (int64_t)e7;
  snprintf(out, cap, "%ld.%06ld %c", (long)(a / 10000000), (long)((a % 10000000) / 10), e7 < 0 ? neg : pos);
}

void gpsui_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG); ui_statusBar(c, nullptr);
  if (s_view == GV_SETTIME) {
    ui_header(c, "Set time", "Time");
    ui_textCentered(c, TFT_W / 2, 48, 1, Theme::TEXT_DIM, "Date (DD / MM / YYYY)");
    ui_textCentered(c, TFT_W / 2, 114, 1, Theme::TEXT_DIM, "Time (24h, IST)");
    struct Box { int16_t x, y, w; };
    static const Box B[TF_COUNT] = {{26, 62, 48}, {88, 62, 48}, {150, 62, 68}, {68, 128, 48}, {128, 128, 48}};
    for (uint8_t i = 0; i < TF_COUNT; i++) {
      if (!c.intersects(B[i].y, 32)) continue;
      if (i == s_tsel) ui_focusRect(c, B[i].x, B[i].y, B[i].w, 32, 8);
      else { c.fillRoundRect(B[i].x, B[i].y, B[i].w, 32, 8, Theme::SURFACE); c.drawRoundRect(B[i].x, B[i].y, B[i].w, 32, 8, Theme::BORDER); }
      char t[8]; snprintf(t, sizeof(t), i == TF_YEAR ? "%04d" : "%02d", (int)s_tf[i]);
      ui_labelCentered(c, (int16_t)(B[i].x + B[i].w / 2), (int16_t)(B[i].y + 9), Theme::TEXT, t, true);
    }
    ui_labelCentered(c, 81, 70, Theme::TEXT_DIM, "/"); ui_labelCentered(c, 143, 70, Theme::TEXT_DIM, "/"); ui_labelCentered(c, 122, 136, Theme::TEXT_DIM, ":");
    ui_info(c, 180, "UP/DOWN change   LEFT/RIGHT field"); ui_info(c, 194, "Or type digits directly on 0-9");
    ui_softkeys(c, "", "Save", "Cancel"); return;
  }
  ui_header(c, "GPS status", s_parent);
  const uint32_t now = millis(); const GpsData& g = gps_data(); const GpsLogStatus& ls = gpslog_status();
  char b[40], a[20], o[20]; int16_t y = 44; const int16_t P = 20;
  const bool fix = gps_hasFix(now), rx = gps_receiving(now);
  ui_kv(c, y, "State", fix ? "Fix active" : (rx ? "Searching..." : "No data on GPIO16"), fix ? Theme::OK : (rx ? Theme::WARN : Theme::ERR)); y += P;
  snprintf(b, sizeof(b), "%u   HDOP %.1f", (unsigned)g.sats, (double)g.hdop); ui_kv(c, y, "Sats", rx ? b : "-"); y += P;
  fmtDeg(a, sizeof(a), g.latE7, 'N', 'S'); fmtDeg(o, sizeof(o), g.lonE7, 'E', 'W');
  ui_kv(c, y, "Lat", fix ? a : "-"); y += P;
  ui_kv(c, y, "Lon", fix ? o : "-"); y += P;
  snprintf(b, sizeof(b), "%.0f m  %.1f km/h", (double)g.altM, (double)g.speedKmh); ui_kv(c, y, "Alt / spd", fix ? b : "-"); y += P;
  snprintf(b, sizeof(b), "%s (%lu pts)", ls.enabled ? "Recording" : "Off", (unsigned long)ls.logged); ui_kv(c, y, "Timeline", b, ls.enabled ? Theme::ERR : Theme::TEXT_DIM); y += P;
  snprintf(b, sizeof(b), "%lu rx  %lu bad", (unsigned long)g.charsSeen, (unsigned long)g.badChecksum); ui_kv(c, y, "NMEA", b, Theme::TEXT_DIM);
  ui_softkeys(c, "", gpslog_enabled() ? "Log off" : "Log on", "Back");
}
