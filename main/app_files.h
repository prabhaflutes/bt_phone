#pragma once
// =====================================================================
//  BaseOS Lite - app_files.h
//  SD card manager: browse, run .bin apps (SELECT), Force re-flash, create folders / empty files
//  (T9 name entry) and delete files or whole folders with a confirmation dialog.
// =====================================================================
#include "ui_common.h"

void files_enter();
bool files_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav);
bool files_tick(uint32_t now);                       // T9 multi-tap commit timeout
void files_draw(StripCanvas& c);
void files_setSafeMode(bool safe);
