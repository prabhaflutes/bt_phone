#pragma once
#include "ui_common.h"
void launcher_enter();
bool launcher_update(uint32_t jp, uint32_t jpr, uint32_t lp, NavRequest& nav);
bool launcher_poll();
bool launcher_tick(uint32_t now);
void launcher_draw(StripCanvas& c);
void launcher_appsChanged();
void launcher_setSafeMode(bool safe);
void launcher_focusDock0();
void drawer_enter(int8_t pickDockSlot = -1);
void drawer_leave();
bool drawer_update(uint32_t jp, uint32_t jpr, uint32_t lp, NavRequest& nav);
bool drawer_tick(uint32_t now);
void drawer_draw(StripCanvas& c);
