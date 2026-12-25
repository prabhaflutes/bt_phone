#pragma once
#include "ui_common.h"
void    gpsui_enterStatus(const char* parentName);
void    gpsui_enterSetTime();
uint8_t gpsui_update(uint32_t jp, uint32_t jpr);
bool    gpsui_tick(uint32_t now);
void    gpsui_draw(StripCanvas& c);
