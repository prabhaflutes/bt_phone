#pragma once
// =====================================================================
//  BaseOS Unified v4.2 - app_tools.h
//  Three compact, near-zero-RAM native utilities:
//    1. Offline Voice Memos (SCR_MEMOS)  -> 8 kHz WAV on SD (/memos/)
//    2. Alarms & Countdown Timer (SCR_TOOLS) -> IST alarm + timer
//    3. Emergency SOS (SCR_SOS) -> Live GPS + 112 + Speed Dial #2 + Siren
// =====================================================================
#include "ui_common.h"
#include "screens.h"

void tools_init();
// Runs every loop() pass! Returns true if an Alarm or Timer just fired (wakes OS & jumps to SCR_TOOLS)
bool tools_bgTick(uint32_t now);
bool tools_alertActive();

// Voice Memos (SCR_MEMOS)
void memos_enter();
void memos_leave();
bool memos_tick(uint32_t now);
bool memos_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
void memos_draw(StripCanvas& c);

// Alarms & Timer (SCR_TOOLS)
void tools_enter();
void tools_leave();
bool tools_tick(uint32_t now);
bool tools_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
void tools_draw(StripCanvas& c);

// Emergency SOS (SCR_SOS)
void sos_enter();
void sos_leave();
bool sos_tick(uint32_t now);
bool sos_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
void sos_draw(StripCanvas& c);
