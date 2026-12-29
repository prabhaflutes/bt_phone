#pragma once
#include "ui_common.h"
#include "screens.h"
void quick_enter(ScreenId returnTo = SCR_HOME);
bool quick_update(uint32_t jp, uint32_t jpr, uint32_t lp, bool fromMirror, NavRequest& nav);
bool quick_tick(uint32_t now);
void quick_draw(StripCanvas& c);
ScreenId quick_returnScreen();
