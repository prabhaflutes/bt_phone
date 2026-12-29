#pragma once
// =====================================================================
//  BaseOS Unified v2.0 - app_runtime.h
//  Zero-reboot Instant App Runtime for /apps/*.bapp scripts.
//  * Opens in <20 ms, keeps Wi-Fi & Phone Web Mirror live continuously.
//  * Records draw commands into a lightweight Display List so both the
//    ST7789 strip renderer and Phone Web Mirror run at native C++ speed.
//  * Strict step budget & bounds checks: a buggy app shows an error card
//    and exits cleanly instead of hanging or crashing the ESP32.
// =====================================================================
#include "ui_common.h"

bool runtime_open(const char* path);
void runtime_close();
bool runtime_active();
bool runtime_busy();
bool runtime_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
bool runtime_tick(uint32_t now);
void runtime_draw(StripCanvas& c);
