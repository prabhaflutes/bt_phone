#pragma once
#include "ui_common.h"
enum NotifLevel : uint8_t { NL_INFO = 0, NL_OK = 1, NL_WARN = 2, NL_ERR = 3 };
void    notify_push(const char* title, const char* body, uint8_t level, NavTarget onAction = NAV_NONE);
uint8_t notify_unread();
uint8_t notify_count();
bool    notify_takeDirty();
void    notify_clear();
void    notify_loadPending();
void    notify_setBootQuiet(bool quiet);
void notify_enter();
bool notify_update(uint32_t jp, uint32_t jpr, NavRequest& nav);
void notify_draw(StripCanvas& c);
