#pragma once
// =====================================================================
//  BaseOS Lite - settings_store.h
//  Small persistent flags in NVS (Preferences namespace "baseos"), the boot-time
//  Bluetooth RAM release and factory reset.
// =====================================================================
#include <Arduino.h>

struct SettingsData {
  bool wifiOn;     // Wi-Fi radio enabled (only used by SyncApp / dev web-mirror mode)
  bool gpsLog;     // GPS timeline logger enabled
};

void settings_load();                          // once, early in setup()
const SettingsData& settings_get();
void settings_setWifi(bool on);                // each setter writes NVS immediately
void settings_setGpsLog(bool on);

// RAM part only: touches no shared (RTC) state, so it can run before shared_init().
void settings_releaseBluetoothRam();

// Hands the whole Bluetooth controller RAM (~65-115 KB) back to the heap until the next reboot.
// Call at the very start of setup(); safe to call more than once. Updates gShared.btEnabled = 0.
void settings_releaseBluetooth();

[[noreturn]] void settings_factoryReset();     // erases all NVS, clears gShared, restarts
