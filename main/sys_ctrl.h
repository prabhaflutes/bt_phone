#pragma once
#include "ui_common.h"
#include "display_strip.h"

enum LiveCardSrc : uint8_t { LC_WEATHER = 0, LC_GPS = 1 };
enum Aux1Action  : uint8_t { AUX_TORCH = 0, AUX_CONTROL = 1, AUX_MAP = 2, AUX_NONE = 3 };

struct SysPrefs {
  uint8_t brightness;
  uint8_t timeoutIdx;
  bool    lockOnTimeout;
  uint8_t volume;
  bool    mute;
  uint8_t themeIdx;
  uint8_t liveCardSrc;
  uint8_t aux1Action;
  bool    autoTime;
  bool    mirrorOn;
  char    mirrorPin[8];
};

void sys_begin(DisplayStrip& d);
const SysPrefs& sys_prefs();
void sys_setBrightness(uint8_t pct);
void sys_setTimeoutIdx(uint8_t idx);
void sys_setLockOnTimeout(bool on);
void sys_setVolume(uint8_t pct);
void sys_setMute(bool mute);
void sys_setThemeIdx(uint8_t idx);
void sys_setLiveCardSrc(uint8_t src);
void sys_setAux1Action(uint8_t act);
void sys_setAutoTime(bool on);
void sys_setMirrorOn(bool on);
void sys_setMirrorPin(const char* pin);

uint8_t     sys_effectiveVolume();
const char* sys_timeoutLabel(uint8_t idx);
const char* sys_liveCardLabel(uint8_t src);
const char* sys_aux1Label(uint8_t act);
bool        sys_backlightPwm();

void     sys_ram(uint64_t& used, uint64_t& total);
uint32_t sys_largestBlock();
uint32_t sys_sketchKb();       // cached ONCE at boot (avoids 15x flash hash watchdog reboot!)
uint32_t sys_flashMb();

void sys_activity(uint32_t now);
bool sys_screenOff();
void sys_wake();
bool sys_tick(uint32_t now);

void sys_flashlight(bool on);
bool sys_flashlightOn();
void sys_flashDraw(StripCanvas& c);

void sys_lock();
bool sys_locked();
bool sys_lockUpdate(uint32_t jp, uint32_t now);
void sys_lockDraw(StripCanvas& c);
