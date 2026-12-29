#include <SD.h>
#include <time.h>
#include <math.h>
#include "baseos_config.h"
#include "gps_logger.h"
#include "gps_nmea.h"
#include "sd_storage.h"
#include "settings_store.h"

struct Pt {
  uint32_t epoch;      // UTC seconds from the GPS itself
  int32_t  lat, lon;   // degrees * 1e7
  int16_t  altDm;      // decimeters
  uint16_t speedD;     // km/h * 10
};                     // 16 bytes

static bool     s_enabled = false;
static Pt       s_buf[TRACK_BUF_POINTS];
static uint8_t  s_n = 0;
static bool     s_haveLast = false;
static int32_t  s_lastLat = 0, s_lastLon = 0;
static uint32_t s_lastEpoch = 0;
static uint32_t s_lastFixSeq = 0;
static uint32_t s_lastFlushMs = 0;
static uint32_t s_retryAt = 0;
static GpsLogStatus s_st;

// ---------------------------------------------------------------------
//  Helpers
// ---------------------------------------------------------------------
// Squared distance in m^2 (equirectangular: fine for a few metres).
static float dist2(int32_t la1, int32_t lo1, int32_t la2, int32_t lo2) {
  const float dLat = (float)(la2 - la1) * 0.01111949f;                 // m per 1e-7 deg of latitude
  const float latRad = (float)la2 * 1.7453293e-9f;                     // 1e-7 deg -> radians
  const float dLon = (float)(lo2 - lo1) * 0.01111949f * cosf(latRad);
  return dLat * dLat + dLon * dLon;
}

static int fmtDeg(char* out, size_t cap, int32_t e7) {
  const int64_t a = e7 < 0 ? -(int64_t)e7 : (int64_t)e7;
  return snprintf(out, cap, "%s%ld.%07ld", e7 < 0 ? "-" : "", (long)(a / 10000000), (long)(a % 10000000));
}

static int formatLine(char* out, size_t cap, const Pt& p, const struct tm& t) {
  char la[20], lo[20];
  fmtDeg(la, sizeof(la), p.lat);
  fmtDeg(lo, sizeof(lo), p.lon);
  const int a = p.altDm;
  const unsigned ua = (unsigned)(a < 0 ? -a : a);
  return snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d" TZ_OFFSET_STR ",%s,%s,%s%u.%u,%u.%u\n",
                  t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec,
                  la, lo, a < 0 ? "-" : "", ua / 10, ua % 10, (unsigned)(p.speedD / 10), (unsigned)(p.speedD % 10));
}

// Writes every buffered point, one append (and one close) per calendar day.
static bool flushBuffer() {
  if (s_n == 0) return true;
  if (!sd_ready()) {
    s_st.lastFlushOk = false;
    return false;
  }
  if (!SD.exists(TRACK_DIR)) SD.mkdir(TRACK_DIR);

  uint8_t done = 0;
  bool ok = true;
  while (done < s_n && ok) {
    time_t t0 = (time_t)s_buf[done].epoch + TZ_OFFSET_SEC;      // IST calendar date, independent of TZ
    struct tm d0;
    gmtime_r(&t0, &d0);

    char path[40];
    snprintf(path, sizeof(path), TRACK_DIR "/%04d-%02d-%02d.csv", d0.tm_year + 1900, d0.tm_mon + 1, d0.tm_mday);

    char out[384];                                                         // stack scratch: no permanent burst buffer
    size_t len = 0;
    if (!SD.exists(path)) {
      const int h = snprintf(out, sizeof(out), "time,lat,lon,alt,speed\n");
      if (h > 0) len = (size_t)h;
    }
    File f = SD.open(path, FILE_APPEND);
    if (!f) { ok = false; break; }

    uint8_t j = done;
    bool werr = false;
    while (j < s_n) {
      time_t tj = (time_t)s_buf[j].epoch + TZ_OFFSET_SEC;
      struct tm dj;
      gmtime_r(&tj, &dj);
      if (dj.tm_yday != d0.tm_yday || dj.tm_year != d0.tm_year) break;     // next day -> next file
      if (len + 90 > sizeof(out)) {                                        // buffer nearly full: write it out
        if (f.write((const uint8_t*)out, len) != len) { werr = true; break; }
        len = 0;
      }
      const int n = formatLine(out + len, sizeof(out) - len, s_buf[j], dj);
      if (n < 0 || (size_t)n >= sizeof(out) - len) break;
      len += (size_t)n;
      j++;
    }
    if (!werr && len > 0 && f.write((const uint8_t*)out, len) != len) werr = true;
    f.close();
    if (werr || j == done) { ok = false; break; }

    strncpy(s_st.file, path, sizeof(s_st.file) - 1);
    s_st.file[sizeof(s_st.file) - 1] = '\0';
    done = j;
  }

  if (done > 0) {                                                          // drop what reached the card
    memmove(&s_buf[0], &s_buf[done], (size_t)(s_n - done) * sizeof(Pt));
    s_n = (uint8_t)(s_n - done);
    s_st.flushes++;
  }
  s_st.lastFlushOk = ok;
  if (!ok && !sd_probe()) sd_markLost();                                   // card pulled: stop touching it
  return ok;
}

static void addPoint(const GpsData& g) {
  if (s_n >= TRACK_BUF_POINTS) {                                           // SD keeps failing: forget the oldest
    memmove(&s_buf[0], &s_buf[1], (size_t)(TRACK_BUF_POINTS - 1) * sizeof(Pt));
    s_n--;
    s_st.dropped++;
  }
  if (s_n == 0) s_lastFlushMs = millis();                                  // idle timer starts with the first point
  Pt& p = s_buf[s_n++];
  p.epoch = g.epoch;
  p.lat = g.latE7;
  p.lon = g.lonE7;
  float alt = g.altM * 10.0f;
  if (alt > 32000.0f) alt = 32000.0f;
  if (alt < -32000.0f) alt = -32000.0f;
  p.altDm = (int16_t)alt;
  float sp = g.speedKmh * 10.0f;
  if (sp < 0) sp = 0;
  if (sp > 65000.0f) sp = 65000.0f;
  p.speedD = (uint16_t)sp;
  s_st.logged++;
}

static void consider(const GpsData& g) {
  if (s_haveLast) {
    if ((int32_t)(g.epoch - s_lastEpoch) < 1) return;                      // at most 1 Hz
    if (dist2(s_lastLat, s_lastLon, g.latE7, g.lonE7) < TRACK_MIN_MOVE_M * TRACK_MIN_MOVE_M) {
      s_st.skipped++;                                                      // stationary drift
      return;
    }
  }
  addPoint(g);
  s_haveLast = true;
  s_lastLat = g.latE7;
  s_lastLon = g.lonE7;
  s_lastEpoch = g.epoch;
}

// ---------------------------------------------------------------------
//  Public API
// ---------------------------------------------------------------------
void gpslog_begin() {
  memset(&s_st, 0, sizeof(s_st));
  s_enabled = settings_get().gpsLog;
  s_n = 0;
  s_haveLast = false;
  s_st.enabled = s_enabled;
  s_st.lastFlushOk = true;
}

bool gpslog_enabled() { return s_enabled; }

void gpslog_setEnabled(bool on) {
  if (on == s_enabled) return;
  if (!on) flushBuffer();                      // best effort
  s_enabled = on;
  settings_setGpsLog(on);
  s_haveLast = false;
  s_retryAt = 0;
  if (on) {
    s_st.logged = s_st.skipped = s_st.dropped = 0;
    s_n = 0;
    s_lastFixSeq = gps_data().fixSeq;          // do not log a fix that was already there
  }
  s_st.enabled = on;
}

void gpslog_flushNow() {
  if (s_n > 0) flushBuffer();
}

const GpsLogStatus& gpslog_status() { return s_st; }

void gpslog_update(uint32_t now, bool busy) {
  s_st.enabled = s_enabled;
  s_st.sdOk = sd_ready();
  s_st.buffered = s_n;
  if (!s_enabled) return;

  const GpsData& g = gps_data();
  const bool fix = gps_hasFix(now) && g.dateTimeValid;
  s_st.waitingFix = !fix;

  if (fix && sd_ready() && g.fixSeq != s_lastFixSeq) {
    s_lastFixSeq = g.fixSeq;
    consider(g);
    s_st.buffered = s_n;
  }

  // Flush policy: when 20 are waiting, or the oldest has waited 2 minutes. While a key
  // is down the burst is postponed (an SD append can take tens of ms) unless the
  // buffer is completely full.
  const bool full = (s_n >= TRACK_BUF_POINTS);
  const bool due = (s_n >= TRACK_FLUSH_AT) ||
                   (s_n > 0 && (uint32_t)(millis() - s_lastFlushMs) >= TRACK_FLUSH_IDLE_MS)   /* live clock: s_lastFlushMs may be newer than "now" */;
  if (due && (!busy || full) && (int32_t)(now - s_retryAt) >= 0) {
    if (flushBuffer()) s_lastFlushMs = now;
    else s_retryAt = now + 10000;              // SD trouble: try again in 10 s, keep the points
    s_st.buffered = s_n;
  }
}
