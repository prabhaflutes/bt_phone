#pragma once
// =====================================================================
//  BaseOS Unified v4.0 - app_phone.h
//  Integrated Feature-Phone UI (Instant Dial, Active Call, Incoming Override,
//  In-Call DTMF, Recents Hub, BT Pairing & Audio Tests)
// =====================================================================
#include "ui_common.h"
#include "screens.h"

void phone_init();
void phone_enter(uint8_t mode = 0, char initialDigit = 0); // 0=Hub, 1=Dialer, 2=Active/Incoming, 3=BT Status
void phone_leave();

// Runs EVERY loop() pass regardless of active screen!
// Returns true if an incoming call just started (OS wakes, overrides lock, jumps to SCR_PHONE!)
bool phone_bgTick(uint32_t now);
bool phone_tick(uint32_t now);
bool phone_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
void phone_draw(StripCanvas& c);

// Status & Home Live Card hooks
bool phone_callActiveOrRinging();
bool phone_isIncomingRinging();
bool phone_handleLockedKeys(uint32_t jp); // ACTION answers, BACK declines even while Pocket Locked!
bool phone_liveCardInfo(char* titleOut, size_t tCap, char* subOut, size_t sCap, char* idOut, size_t idCap);

// Speed Dial (keys '2'..'9', saved in NVS)
bool phone_speedDialGet(char keyDigit, char* out, size_t cap);
void phone_speedDialSet(char keyDigit, const char* number);
bool phone_trySpeedDial(char keyDigit);
