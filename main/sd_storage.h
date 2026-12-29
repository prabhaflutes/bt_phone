#pragma once
// =====================================================================
//  BaseOS - sd_storage.h
//  One place that owns the SD mount state so the launcher, file manager
//  and (later) app store agree on whether a card is usable.
//
//  Arduino's SD driver does not notice card removal by itself. Rule for
//  all callers: if ANY SD operation fails, call sd_probe(); if that fails
//  too, call sd_markLost() and show the "No SD card" state. Never retry
//  sd_mount() automatically: SD.begin() on an empty slot blocks ~1 s.
// =====================================================================
#include <Arduino.h>
#include "baseos_config.h"

#define APPS_DIR "/apps"

bool        sd_mount();        // (re)mount, creates /apps if missing. Blocking.
bool        sd_ready();        // last known state, no I/O
bool        sd_probe();        // cheap liveness check (opens "/")
void        sd_markLost();     // unmount after a failed operation
uint32_t    sd_sizeMb();
const char* sd_typeName();
// Used / total bytes of the card. total is free to read; "used" needs a scan of the whole FAT, which can
// take SEVERAL SECONDS on a 32 GB card at 4 MHz. So sd_usage() NEVER scans: it returns the last value
// (kept in RAM and NVS, shown with a "~") and sets *known = false when there is none yet. Only
// sd_usageRefresh() scans, and only when the user asks (Settings > Device details > SELECT).
bool        sd_usage(uint64_t& used, uint64_t& total, bool* known = nullptr);
void        sd_usageRefresh();               // BLOCKING
const char* sd_baseName(const char* path);   // part after the last '/', never NULL
