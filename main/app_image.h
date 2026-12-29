#pragma once
// =====================================================================
//  BaseOS - app_image.h
//  Helpers shared by the App Store and the SD -> OTA launcher:
//    * standard IEEE CRC32 (same value as zlib / Python zlib.crc32)
//    * sanity check of an ESP32 application image header
// =====================================================================
#include <Arduino.h>

// Start with crc = 0xFFFFFFFF, feed data with crc32_update(), finish with ~crc.
static inline uint32_t crc32_update(uint32_t crc, const uint8_t* d, size_t n) {
  static const uint32_t T[16] = {
      0x00000000UL, 0x1DB71064UL, 0x3B6E20C8UL, 0x26D930ACUL,
      0x76DC4190UL, 0x6B6B51F4UL, 0x4DB26158UL, 0x5005713CUL,
      0xEDB88320UL, 0xF00F9344UL, 0xD6D6A3E8UL, 0xCB61B38CUL,
      0x9B64C2B0UL, 0x86D3D2D4UL, 0xA00AE278UL, 0xBDBDF21CUL};
  while (n--) {
    crc ^= *d++;
    crc = T[crc & 0x0F] ^ (crc >> 4);
    crc = T[crc & 0x0F] ^ (crc >> 4);
  }
  return crc;
}

static inline uint32_t crc32_buf(const void* d, size_t n) {
  return ~crc32_update(0xFFFFFFFFUL, (const uint8_t*)d, n);
}

// Looks at the first bytes of an image (esp_image_header_t):
//   [0] 0xE9 magic, [1] segment count (1..16), [12..13] chip id (0 = ESP32)
// Needs at least 14 bytes. On failure *why points at a short reason.
static inline bool app_image_header_ok(const uint8_t* h, size_t n, const char** why) {
  const char* w = nullptr;
  if (!h || n < 14)                 w = "Image too short";
  else if (h[0] != 0xE9)            w = "Not an ESP32 image (bad magic)";
  else if (h[1] == 0 || h[1] > 16)  w = "Bad image header";
  else if (h[12] != 0 || h[13] != 0) w = "Image is not for ESP32";
  if (why) *why = w;
  return w == nullptr;
}
