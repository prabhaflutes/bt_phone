#pragma once
// =====================================================================
//  BaseOS - gps_logger.h
//  GPS timeline logger. With a valid fix it records a point at most once a
//  second, skips points < 3 m from the last recorded one (stationary drift),
//  keeps them in a small RAM buffer and appends them to
//  /tracks/YYYY-MM-DD.csv (IST date) in ONE burst: "time,lat,lon,alt,speed".
// =====================================================================
#include <Arduino.h>

struct GpsLogStatus {
  bool     enabled;
  bool     waitingFix;     // enabled but no valid fix right now
  bool     sdOk;
  bool     lastFlushOk;
  uint8_t  buffered;       // points waiting in RAM
  uint32_t logged;         // points recorded since enabled
  uint32_t skipped;        // dropped by the stationary filter
  uint32_t dropped;        // lost because the SD kept failing and RAM filled up
  uint32_t flushes;        // successful SD bursts
  char     file[28];       // last file written
};

void gpslog_begin();                           // after settings_load()
void gpslog_update(uint32_t now, bool busy);   // every loop(); busy = a key is down (defers the SD burst)
void gpslog_setEnabled(bool on);               // persists; flushes when turned off
bool gpslog_enabled();
void gpslog_flushNow();                        // best effort, e.g. before a restart
const GpsLogStatus& gpslog_status();
