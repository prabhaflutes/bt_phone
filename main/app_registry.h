#pragma once
#include "ui_common.h"

constexpr uint8_t REG_MAX_APPS = 64;
constexpr uint8_t DOCK_SLOTS   = 4;

enum AppKind : uint8_t { AK_BUILTIN = 0, AK_BAPP = 1, AK_BIN = 2 };

struct AppItem {
  char     id[36];
  char     name[24];
  char     file[32];
  uint8_t  kind;
  uint8_t  icon;
  uint16_t color;
  uint32_t lastUsed;
};

struct WeatherSnap {
  bool valid;
  char temp[12];
  char cond[20];
  char updated[16];
};

void     reg_init();
void     reg_markStale();
void     reg_scanStart();
bool     reg_scanStep(uint8_t budget);
bool     reg_scanning();
uint8_t  reg_count();
const AppItem& reg_item(uint8_t i);
int8_t   reg_findById(const char* id);
void     reg_setSortRecent(bool recent);
bool     reg_sortRecent();
void     reg_recordUse(const char* id);
bool     reg_launchItem(const AppItem& a, NavRequest& nav, bool force = false);

const char* dock_get(uint8_t slot);
void        dock_set(uint8_t slot, const char* id);
void        dock_clear(uint8_t slot);
void        dock_swap(uint8_t a, uint8_t b);
void        dock_removeId(const char* id);
int8_t      dock_findEmpty();
int8_t      dock_findId(const char* id);

void               reg_reloadWeatherCache();
const WeatherSnap& reg_weatherCache();
