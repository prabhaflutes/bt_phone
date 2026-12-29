#pragma once
// =====================================================================
//  BaseOS - gps_nmea.h
//  Non-blocking NMEA reader on UART2 (RX only). Parses $xxRMC (date, time,
//  position, speed) and $xxGGA (altitude, satellites, fix quality) for any
//  talker ID (GP, GN, GL, BD...). Fixed buffers only, no heap.
// =====================================================================
#include <Arduino.h>
#include "baseos_config.h"

struct GpsData {
  // From RMC
  bool     fixValid;          // RMC status 'A'
  bool     dateTimeValid;     // fixValid and the date is sane (year 2024..2099)
  uint16_t year;
  uint8_t  month, day, hour, minute, second;   // UTC
  uint32_t epoch;             // UTC seconds since 1970 (valid when dateTimeValid)
  int32_t  latE7, lonE7;      // degrees * 1e7, south/west negative
  float    speedKmh;
  // From GGA
  uint8_t  fixQuality;        // 0 = none, 1 = GPS, 2 = DGPS ...
  uint8_t  sats;
  float    hdop;
  float    altM;              // meters, valid when fixQuality > 0
  // Bookkeeping
  uint32_t lastRmcMs;         // millis() of the last valid RMC
  uint32_t fixSeq;            // increments with every valid RMC
  uint32_t charsSeen;         // total bytes received (wiring check)
  uint32_t lastCharMs;
  uint32_t badChecksum;
};

void gps_begin();
void gps_poll();                          // call every loop(); drains the UART without blocking
const GpsData& gps_data();
bool gps_hasFix(uint32_t now);            // valid fix and a fresh RMC (< 3 s old)
bool gps_receiving(uint32_t now);         // any bytes in the last 3 s
void gps_publishShared();                 // 1 Hz: copy fix/lat/lon into gShared for apps
