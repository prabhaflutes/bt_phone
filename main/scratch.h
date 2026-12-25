#pragma once
#include <Arduino.h>
constexpr uint8_t HOME_MAX_APPS = 60;
constexpr uint8_t FILES_MAX     = 40;
constexpr size_t  APP_FILE_MAX  = 32;
struct FileEntry { char name[28]; bool dir; uint32_t size; };
union Scratch {
  struct { char file[HOME_MAX_APPS][APP_FILE_MAX]; uint8_t count; } home;
  struct { FileEntry e[FILES_MAX]; uint8_t n; } files;
};
extern Scratch g_scratch;
