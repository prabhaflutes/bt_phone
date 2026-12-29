#pragma once
// =====================================================================
//  BaseOS - shared_state.h
//  State kept in RTC slow memory so it survives software resets and
//  the ota_0 <-> ota_1 hand-off. Validated by magic + version + size +
//  CRC32; if anything is off it is rebuilt (the device ID is derived
//  from the eFuse MAC, so nothing is lost).
//
//  USAGE: in exactly ONE .cpp/.ino of each firmware, write
//      #define SHARED_STATE_IMPL
//  before including this header. Everyone else just includes it.
// =====================================================================
#include <Arduino.h>
#include <esp_system.h>
#include <stddef.h>
#include <string.h>

#define SHARED_STATE_MAGIC   0xB05E0517UL
#define SHARED_STATE_VERSION 1

struct SharedOSState {
  uint32_t magic;
  uint16_t version;
  uint16_t size;
  char     deviceId[12];      // "DEV-XXXX"
  char     macStr[18];        // "AA:BB:CC:DD:EE:FF"
  uint8_t  wifiEnabled;
  uint8_t  wifiConnected;
  uint8_t  btEnabled;
  int8_t   batteryPct;        // -1 = unknown / no battery
  uint8_t  safeMode;          // 1 = BACK held at boot
  uint8_t  gpsFix;            // reserved for future apps
  int32_t  latE7;             // degrees * 1e7, reserved for future apps
  int32_t  lonE7;
  uint32_t reserved32[4];
  uint32_t crc;               // MUST stay last
};

static_assert(sizeof(SharedOSState) == 72, "SharedOSState layout changed: bump SHARED_STATE_VERSION");

extern SharedOSState gShared;

#ifdef SHARED_STATE_IMPL
RTC_NOINIT_ATTR SharedOSState gShared;
#endif

static inline uint32_t shared_crc32(const uint8_t* p, size_t n) {
  uint32_t c = 0xFFFFFFFFUL;
  while (n--) {
    c ^= *p++;
    for (uint8_t k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320UL & (uint32_t)(-(int32_t)(c & 1)));
  }
  return ~c;
}

static inline void shared_seal() {
  gShared.crc = shared_crc32((const uint8_t*)&gShared, offsetof(SharedOSState, crc));
}

static inline bool shared_valid() {
  if (gShared.magic != SHARED_STATE_MAGIC) return false;
  if (gShared.version != SHARED_STATE_VERSION) return false;
  if (gShared.size != sizeof(SharedOSState)) return false;
  return gShared.crc == shared_crc32((const uint8_t*)&gShared, offsetof(SharedOSState, crc));
}

static inline void shared_fillIdentity() {
  uint64_t mac = ESP.getEfuseMac();            // first octet is the lowest byte
  uint8_t b[6];
  for (uint8_t i = 0; i < 6; i++) b[i] = (uint8_t)(mac >> (8 * i));
  snprintf(gShared.deviceId, sizeof(gShared.deviceId), "DEV-%02X%02X", b[4], b[5]);
  snprintf(gShared.macStr, sizeof(gShared.macStr), "%02X:%02X:%02X:%02X:%02X:%02X",
           b[0], b[1], b[2], b[3], b[4], b[5]);
}

// Call once, early in setup(). Returns true if the previous state survived.
static inline bool shared_init() {
  esp_reset_reason_t r = esp_reset_reason();
  bool coldBoot = (r == ESP_RST_POWERON || r == ESP_RST_BROWNOUT);
  if (!coldBoot && shared_valid()) return true;

  memset(&gShared, 0, sizeof(gShared));
  gShared.magic      = SHARED_STATE_MAGIC;
  gShared.version    = SHARED_STATE_VERSION;
  gShared.size       = sizeof(SharedOSState);
  gShared.batteryPct = -1;
  shared_fillIdentity();
  shared_seal();
  return false;
}
