#pragma once
// =====================================================================
//  BaseOS - wifi_manager.h
//  Non-blocking Wi-Fi: enable/disable, scan, connect, up to 3 saved
//  networks in NVS (most recent first), auto-connect to a saved network.
//  Keeps gShared.wifiEnabled / wifiConnected in sync for the status bar.
//  Saved passwords are stored in plain text in NVS (not encrypted).
// =====================================================================
#include <Arduino.h>

constexpr uint8_t WIFI_MAX_SCAN  = 12;
constexpr uint8_t WIFI_MAX_SAVED = 3;

struct WifiNet {
  char   ssid[33];
  int8_t rssi;
  bool   secure;
  bool   saved;
};

enum WifiConnState : uint8_t { WC_IDLE, WC_CONNECTING, WC_CONNECTED, WC_FAILED };

void wifi_begin();                       // after settings_load()
void wifi_update(uint32_t now);          // every loop(), cheap

bool        wifi_enabled();
void        wifi_setEnabled(bool on);    // persists
void        wifi_setSuspended(bool sus); // radio paused for Bluetooth, setting untouched
bool        wifi_suspended();
bool        wifi_connected();
const char* wifi_currentSsid();          // "" when not connected
int         wifi_rssi();
void        wifi_disconnect();           // drop the link, stay enabled

// Hold off the background auto-connect (scan + connect to a saved network) for `ms`
// milliseconds, e.g. while the user types a password. 0 = resume immediately.
// Call again before the time runs out to keep it paused.
void        wifi_pauseAutoConnect(uint32_t ms);

// Scanning (asynchronous)
void    wifi_scanStart();
int     wifi_scanPoll();                 // -1 running, -2 not scanning / failed, >= 0 results ready
uint8_t wifi_netCount();
const WifiNet& wifi_net(uint8_t i);

// Connecting (asynchronous; pass "" for open networks)
void          wifi_connect(const char* ssid, const char* pass, bool saveOnSuccess);
void          wifi_cancelConnect();
WifiConnState wifi_connState();          // FAILED stays visible ~3 s, then returns to IDLE
const char*   wifi_failReason();

// Saved networks
bool wifi_savedPass(const char* ssid, char* out, size_t cap);   // true if saved
void wifi_forget(const char* ssid);
