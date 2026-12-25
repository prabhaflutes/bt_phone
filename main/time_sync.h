#pragma once
// =====================================================================
//  BaseOS - time_sync.h
//  Keeps the system clock right, shown in IST (UTC+05:30):
//    * Wi-Fi connected  -> NTP (SNTP) owns the clock
//    * Wi-Fi not connected -> GPS RMC UTC date/time (needs a valid fix)
//  The system clock itself runs in UTC; TZ only affects localtime().
// =====================================================================
#include <Arduino.h>

enum TimeSource : uint8_t { TS_NONE = 0, TS_NTP, TS_GPS, TS_MANUAL };

void       time_begin();                // sets TZ, hooks the SNTP callback
void       time_update(uint32_t now);   // every loop(), cheap
void       time_onWifiConnected();      // starts SNTP (called by wifi_manager)

TimeSource time_source();
void       time_setManual(time_t utc);  // user typed the date / time (Settings > GPS & time)
bool       time_isValid();              // clock has been set at least once
int32_t    time_lastSyncAgeSec(uint32_t now);   // -1 = never synced this boot
const char* time_sourceName();          // "NTP" / "GPS" / "none"
