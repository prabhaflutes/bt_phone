#include "gps_nmea.h"
#include "shared_state.h"
#include <ctype.h>
#include <stdlib.h>

static GpsData  s_g;
static char     s_line[100];
static uint8_t  s_len = 0;
static bool     s_over = false;
static uint32_t s_pubAt = 0;

// ---------------------------------------------------------------------
//  Small parsing helpers (integer math, no heap)
// ---------------------------------------------------------------------
static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

static bool twoDigits(const char* s, uint8_t& out) {
  if (!isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1])) return false;
  out = (uint8_t)((s[0] - '0') * 10 + (s[1] - '0'));
  return true;
}

// "hhmmss.sss"
static bool parseTime(const char* s, uint8_t& h, uint8_t& m, uint8_t& sec) {
  if (strlen(s) < 6) return false;
  if (!twoDigits(s, h) || !twoDigits(s + 2, m) || !twoDigits(s + 4, sec)) return false;
  if (sec == 60) sec = 59;                       // leap second
  return h < 24 && m < 60 && sec < 60;
}

// "ddmmyy"
static bool parseDate(const char* s, uint8_t& d, uint8_t& mo, uint16_t& y) {
  if (strlen(s) < 6) return false;
  uint8_t yy;
  if (!twoDigits(s, d) || !twoDigits(s + 2, mo) || !twoDigits(s + 4, yy)) return false;
  y = (uint16_t)(2000 + yy);
  return d >= 1 && d <= 31 && mo >= 1 && mo <= 12;
}

// "ddmm.mmmm" (lat) or "dddmm.mmmm" (lon) + hemisphere -> degrees * 1e7
static bool parseCoord(const char* s, char hemi, int maxDeg, int32_t& out) {
  if (!s || !*s) return false;
  const char* dot = strchr(s, '.');
  const size_t intLen = dot ? (size_t)(dot - s) : strlen(s);
  if (intLen < 3 || intLen > 5) return false;
  const size_t degLen = intLen - 2;

  int32_t deg = 0;
  for (size_t i = 0; i < degLen; i++) {
    if (!isdigit((unsigned char)s[i])) return false;
    deg = deg * 10 + (s[i] - '0');
  }
  int32_t minInt = 0;
  for (size_t i = degLen; i < intLen; i++) {
    if (!isdigit((unsigned char)s[i])) return false;
    minInt = minInt * 10 + (s[i] - '0');
  }
  int32_t frac = 0;
  uint8_t fd = 0;
  if (dot) {
    for (const char* p = dot + 1; *p && fd < 5; p++, fd++) {
      if (!isdigit((unsigned char)*p)) return false;
      frac = frac * 10 + (*p - '0');
    }
  }
  while (fd < 5) { frac *= 10; fd++; }

  const int32_t minE5 = minInt * 100000 + frac;          // minutes * 1e5
  if (deg > maxDeg || minE5 >= 6000000) return false;
  int32_t e7 = deg * 10000000 + (int32_t)(((int64_t)minE5 * 5) / 3);   // minutes/60 in 1e-7 deg

  if (hemi == 'S' || hemi == 'W') e7 = -e7;
  else if (hemi != 'N' && hemi != 'E') return false;
  out = e7;
  return true;
}

// Howard Hinnant's days-from-civil: no dependency on TZ or mktime.
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= (m <= 2);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static uint32_t utcToEpoch(uint16_t y, uint8_t mo, uint8_t d, uint8_t h, uint8_t mi, uint8_t s) {
  const int64_t days = daysFromCivil(y, mo, d);
  return (uint32_t)(days * 86400 + h * 3600 + mi * 60 + s);
}

// ---------------------------------------------------------------------
//  Sentence handlers
// ---------------------------------------------------------------------
static void handleRmc(char** f, uint8_t nf) {
  if (nf < 10) return;
  const bool active = (f[2][0] == 'A');
  s_g.fixValid = active;
  s_g.dateTimeValid = false;
  if (!active) return;

  int32_t lat, lon;
  if (!parseCoord(f[3], f[4][0], 90, lat) || !parseCoord(f[5], f[6][0], 180, lon)) {
    s_g.fixValid = false;
    return;
  }
  s_g.latE7 = lat;
  s_g.lonE7 = lon;
  s_g.speedKmh = strtof(f[7], nullptr) * 1.852f;          // knots -> km/h
  s_g.lastRmcMs = millis();
  s_g.fixSeq++;

  uint8_t hh, mm, ss, dd, mo;
  uint16_t yy;
  if (parseTime(f[1], hh, mm, ss) && parseDate(f[9], dd, mo, yy) && yy >= 2024 && yy <= 2099) {
    s_g.year = yy;
    s_g.month = mo;
    s_g.day = dd;
    s_g.hour = hh;
    s_g.minute = mm;
    s_g.second = ss;
    s_g.epoch = utcToEpoch(yy, mo, dd, hh, mm, ss);
    s_g.dateTimeValid = true;
  }
}

static void handleGga(char** f, uint8_t nf) {
  if (nf < 10) return;
  s_g.fixQuality = (uint8_t)atoi(f[6]);
  s_g.sats = (uint8_t)atoi(f[7]);
  s_g.hdop = strtof(f[8], nullptr);
  if (s_g.fixQuality > 0) s_g.altM = strtof(f[9], nullptr);
}

static void parseSentence(char* s, size_t len) {
  if (len < 9 || s[0] != '$') return;
  char* star = strchr(s, '*');
  if (!star || (star - s) < 6 || strlen(star) < 3) return;

  uint8_t cs = 0;
  for (const char* p = s + 1; p < star; p++) cs ^= (uint8_t)*p;
  const int h1 = hexVal(star[1]), h2 = hexVal(star[2]);
  if (h1 < 0 || h2 < 0 || cs != (uint8_t)((h1 << 4) | h2)) {
    s_g.badChecksum++;
    return;
  }
  *star = '\0';

  const char* type = s + 3;                       // after '$' and the 2-char talker ID
  const bool rmc = (strncmp(type, "RMC", 3) == 0);
  const bool gga = (strncmp(type, "GGA", 3) == 0);
  if (!rmc && !gga) return;

  char* f[16];
  uint8_t nf = 0;
  char* p = s + 1;
  f[nf++] = p;
  while (*p && nf < 16) {
    if (*p == ',') {
      *p = '\0';
      f[nf++] = p + 1;
    }
    p++;
  }
  if (rmc) handleRmc(f, nf);
  else     handleGga(f, nf);
}

// ---------------------------------------------------------------------
//  Public API
// ---------------------------------------------------------------------
void gps_begin() {
  memset(&s_g, 0, sizeof(s_g));
  s_len = 0;
  s_over = false;
  Serial2.setRxBufferSize(1024);        // must be set before begin()
  Serial2.begin(GPS_BAUD, SERIAL_8N1, PIN_GPS_RX, PIN_GPS_TX);
}

void gps_poll() {
  uint16_t budget = 512;                // never spend long here
  while (budget-- && Serial2.available()) {
    const char ch = (char)Serial2.read();
    s_g.charsSeen++;
    s_g.lastCharMs = millis();

    if (ch == '$') {
      s_len = 0;
      s_over = false;
      s_line[s_len++] = ch;
    } else if (s_len == 0) {
      continue;                          // garbage before the first '$'
    } else if (ch == '\n' || ch == '\r') {
      if (s_len > 5 && !s_over) {
        s_line[s_len] = '\0';
        parseSentence(s_line, s_len);
      }
      s_len = 0;
    } else if (s_len < sizeof(s_line) - 1) {
      s_line[s_len++] = ch;
    } else {
      s_over = true;                     // too long: drop this sentence
    }
  }
}

const GpsData& gps_data() { return s_g; }

bool gps_hasFix(uint32_t now) {
  (void)now;
  return s_g.fixValid && s_g.lastRmcMs != 0 && (uint32_t)(millis() - s_g.lastRmcMs) < 3000;
}

bool gps_receiving(uint32_t now) {
  (void)now;
  return s_g.charsSeen > 0 && (uint32_t)(millis() - s_g.lastCharMs) < 3000;
}

void gps_publishShared() {
  const uint32_t now = millis();
  if ((uint32_t)(millis() - s_pubAt) < 1000) return;
  s_pubAt = now;

  const bool fix = gps_hasFix(now);
  bool changed = false;
  if (gShared.gpsFix != (fix ? 1 : 0)) { gShared.gpsFix = fix ? 1 : 0; changed = true; }
  if (fix && (gShared.latE7 != s_g.latE7 || gShared.lonE7 != s_g.lonE7)) {
    gShared.latE7 = s_g.latE7;
    gShared.lonE7 = s_g.lonE7;
    changed = true;
  }
  if (changed) shared_seal();
}
