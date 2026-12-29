#pragma once
#include "ui_common.h"
#include "screens.h"
void settings_enter(uint8_t entryPage = 0, ScreenId returnTo = SCR_HOME);
bool settings_inPassword();
bool settings_update(uint32_t jp, uint32_t jpr, uint32_t lp, bool physOkHeld, bool fromMirror, uint32_t now, NavRequest& nav);
bool settings_tick(uint32_t now);
void settings_draw(StripCanvas& c, bool blankForMirror = false);
ScreenId settings_returnScreen();
