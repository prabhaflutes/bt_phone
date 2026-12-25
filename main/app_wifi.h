#pragma once
#include "ui_common.h"
void    wifiui_enterScan();
void    wifiui_enterSaved();
bool    wifiui_inPassword();
uint8_t wifiui_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now);
bool    wifiui_tick(uint32_t now);
void    wifiui_draw(StripCanvas& c, bool blankForMirror = false);
