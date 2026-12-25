#pragma once
// =====================================================================
//  BaseOS Unified v3.1 - app_map.h
//  High-speed Online + Offline Map:
//    * Automatic Online (when Wi-Fi connected) + Offline (cached SD tiles)
//    * Bulk 16-row strip SD reads (~10x faster panning, zero scanline seek lag)
//    * Non-blocking Core 0 HTTPS tile fetcher + Core 1 RAM-to-SD ROM TJpgDec
//    * 20 km x 20 km multi-zoom (Z11-Z14 + center Z15) background offline downloader
//    * T9 Place Search (OpenStreetMap Nominatim) with destination pin
//    * Daily GPS Timeline logger + interactive Timeline route viewer
// =====================================================================
#include "ui_common.h"

void map_init();
void map_enter();
void map_leave();
void map_clearCache();
bool map_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
bool map_tick(uint32_t now);
void map_bgTick(uint32_t now);  // finishes Core 0 downloads safely even if user left Map
void map_draw(StripCanvas& c);
bool map_busy();                // true while Core 0 tile/search HTTPS is active
