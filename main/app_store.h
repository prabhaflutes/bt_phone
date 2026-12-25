#pragma once
// =====================================================================
//  BaseOS Unified v2.1 - app_store.h
//  Instant Online App Store with SD manifest cache (/apps/_store.json)
//  and non-blocking Core 0 background HTTPS refresh (zero UI freeze!).
// =====================================================================
#include "ui_common.h"

void store_init();
void store_enter();                                   // opens instantaneously from RAM / SD cache
bool store_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
bool store_tick(uint32_t now);                        // called while Store is open
bool store_bgTick(uint32_t now, bool allowPrefetch);  // called every loop() for zero-wait pre-fetch & bg completion
void store_draw(StripCanvas& c);
bool store_busy();                                    // true while downloading an app (full-screen progress)
bool store_bgBusy();                                  // true while Core 0 background manifest fetch is running
