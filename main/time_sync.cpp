#include <time.h>
#include <sys/time.h>
#include "baseos_config.h"
#include "time_sync.h"
#include "gps_nmea.h"
#if TIME_USE_NTP
#include "esp_sntp.h"
#include "wifi_manager.h"
#endif

static volatile bool s_ntpFlag = false;     // set from the SNTP task
static TimeSource    s_src = TS_NONE;
static uint32_t      s_lastSyncMs = 0;
static bool          s_everSynced = false;
static uint32_t      s_lastFixSeq = 0;

#if TIME_USE_NTP
static void onSntpSync(struct timeval* tv) {
  (void)tv;
  s_ntpFlag = true;
}
#endif

void time_begin() {
  setenv("TZ", TZ_POSIX, 1);                // localtime() shows IST even before the first sync
  tzset();
#if TIME_USE_NTP
  sntp_set_time_sync_notification_cb(onSntpSync);
#endif
}

void time_onWifiConnected() {
#if TIME_USE_NTP
  configTzTime(TZ_POSIX, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);   // starts / restarts SNTP
#endif
}

bool time_isValid() {
  return time(nullptr) > 1700000000L;
}

TimeSource time_source() { return s_src; }

const char* time_sourceName() {
  switch (s_src) {
    case TS_NTP: return "NTP";
    case TS_GPS: return "GPS";
    case TS_MANUAL: return "manual";
    default:     return "none";
  }
}

int32_t time_lastSyncAgeSec(uint32_t now) {
  if (!s_everSynced) return -1;
  (void)now;
  return (int32_t)((uint32_t)(millis() - s_lastSyncMs) / 1000UL);
}

void time_setManual(time_t utc) {
  struct timeval tv;
  tv.tv_sec = utc;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  s_src = TS_MANUAL;
  s_lastSyncMs = millis();
  s_everSynced = true;
}

void time_update(uint32_t now) {
  (void)now;
  const uint32_t t0 = millis();               // live clock for every age check (never "now" minus a newer stamp)
  if (s_ntpFlag) {
    s_ntpFlag = false;
    s_src = TS_NTP;
    s_lastSyncMs = t0;
    s_everSynced = true;
  }

#if TIME_USE_NTP
  if (wifi_connected()) return;             // online: NTP owns the clock
#endif

  // Offline fallback: GPS UTC time, only from a valid fix with a sane date.
  const GpsData& g = gps_data();
  if (!g.dateTimeValid || g.fixSeq == s_lastFixSeq) return;
  if ((uint32_t)(millis() - g.lastRmcMs) > 2000) return;      // stale

  bool need = false;
  if (s_src == TS_NONE || s_src == TS_MANUAL) need = true;   // a GPS fix beats a hand-set clock
  else if (s_src == TS_GPS && (uint32_t)(millis() - s_lastSyncMs) > TIME_GPS_RESYNC_MS) need = true;
  else if (s_src == TS_NTP && (uint32_t)(millis() - s_lastSyncMs) > TIME_NTP_STALE_MS) need = true;
  if (!need) return;

  s_lastFixSeq = g.fixSeq;
  struct timeval tv;
  tv.tv_sec = (time_t)g.epoch;              // UTC
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  s_src = TS_GPS;
  s_lastSyncMs = millis();
  s_everSynced = true;
}
