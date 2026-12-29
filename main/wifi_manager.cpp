#include "baseos_config.h"
#if BASEOS_NET            // not compiled (and nothing linked) in handheld mode
#include <WiFi.h>
#include <Preferences.h>
#include <esp_wifi.h>
#include "baseos_config.h"
#include "wifi_manager.h"
#include "notify.h"
#include "settings_store.h"
#include "time_sync.h"
#include "shared_state.h"

// Everything this file prints to Serial starts with "[wifi]". Passwords are never printed.

struct SavedNet {
  char ssid[33];
  char pass[64];
};

// Auto-connect retry timing: the first FAST_ROUNDS failed rounds retry quickly, then slow down.
static constexpr uint32_t RETRY_FAST_MS = 12000;
static constexpr uint32_t RETRY_SLOW_MS = 30000;
static constexpr uint8_t  FAST_ROUNDS   = 10;
// Bump this to make every device run the "make sure the default network is saved" step once more.
static constexpr uint8_t  SEED_VERSION  = 2;

static SavedNet s_saved[WIFI_MAX_SAVED];
static uint8_t  s_savedN = 0;

static bool          s_enabled = false;
static bool          s_suspended = false;      // radio paused for Bluetooth (not persisted)
static WifiConnState s_cs = WC_IDLE;
static char          s_ssid[33] = "";
static char          s_pendPass[64] = "";
static bool          s_saveOnOk = false;
static uint32_t      s_connStart = 0;
static uint32_t      s_failAt = 0;
static char          s_fail[24] = "";
static uint16_t      s_attempt = 0;             // connection attempts since boot (log numbering)

static WifiNet  s_nets[WIFI_MAX_SCAN];
static uint8_t  s_netN = 0;
static bool     s_scanning = false;
static bool     s_scanAuto = false;
static uint16_t s_scanCount = 0;
static uint32_t s_nextAuto = 0;
static uint32_t s_pauseUntil = 0;               // 0 = auto-connect not paused
static uint8_t  s_failStreak = 0;

static uint8_t  s_lastFlags = 0xFF;

// Disconnect events from the Wi-Fi stack (written from the event task, read from loop())
static volatile uint16_t s_evCount = 0;
static volatile uint8_t  s_evReason = 0;
static uint16_t s_evAtStart = 0;                // s_evCount when the current attempt began
static uint16_t s_evLogged = 0;
static uint32_t s_evLoggedAt = 0;
static int      s_lastStatus = -1;
static uint32_t s_lastNote = 0;

static void cpy(char* dst, size_t cap, const char* src) {
  if (!dst || cap == 0) return;
  size_t i = 0;
  if (src) {
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
  }
  dst[i] = '\0';
}

static uint32_t autoDelay() {
  return s_failStreak < FAST_ROUNDS ? RETRY_FAST_MS : RETRY_SLOW_MS;
}

// ---------------------------------------------------------------------
//  Log helpers
// ---------------------------------------------------------------------
static const char* statusName(int s) {
  switch (s) {
    case WL_IDLE_STATUS:     return "IDLE";
    case WL_NO_SSID_AVAIL:   return "NO_SSID_AVAIL";
    case WL_SCAN_COMPLETED:  return "SCAN_COMPLETED";
    case WL_CONNECTED:       return "CONNECTED";
    case WL_CONNECT_FAILED:  return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONNECTION_LOST";
    case WL_DISCONNECTED:    return "DISCONNECTED";
    default:                 return "?";
  }
}

static const char* reasonName(uint8_t r) {
  switch (r) {
    case 2:   return "AUTH_EXPIRE";
    case 8:   return "ASSOC_LEAVE (we disconnected)";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT (wrong password?)";
    case 201: return "NO_AP_FOUND (hotspot not heard)";
    case 202: return "AUTH_FAIL (wrong password?)";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT (wrong password?)";
    case 205: return "CONNECTION_FAIL";
    case 210: return "NO_AP_FOUND_W_COMPATIBLE_SECURITY";
    case 211: return "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD";
    case 212: return "NO_AP_FOUND_IN_RSSI_THRESHOLD";
    default:  return "other";
  }
}

static const char* csName(WifiConnState s) {
  switch (s) {
    case WC_IDLE:       return "idle";
    case WC_CONNECTING: return "connecting";
    case WC_CONNECTED:  return "connected";
    default:            return "failed";
  }
}

static void onWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    s_evReason = info.wifi_sta_disconnected.reason;
    s_evCount = (uint16_t)(s_evCount + 1);
  }
}

// ---------------------------------------------------------------------
//  Fast reconnect: the channel + BSSID of the last network that worked are kept in NVS ("baseos":
//  w_ssid / w_ch / w_bssid). Connecting with them skips the all-channel scan, so Wi-Fi is back about
//  2-3 s sooner after every app switch (each switch is a reboot). If the cached values fail (moved
//  to another access point, router changed channel), the 5 s fast attempt falls back to a normal
//  scan + connect automatically. DHCP is NOT cached (a phone hotspot can change subnet).
// ---------------------------------------------------------------------
static bool    s_fastOk = false;            // a usable cache entry was found in NVS
static bool    s_fastBad = false;           // it did not work this session: use the normal path
static bool    s_useFast = false;           // the CURRENT attempt uses it
static bool    s_fastBootTried = false;     // the automatic boot-time attempt was made
static char    s_fastSsid[33] = "";
static uint8_t s_fastCh = 0;
static uint8_t s_fastBssid[6];
static constexpr uint32_t FAST_CONNECT_TIMEOUT_MS = 5000;

static void loadFast() {
  s_fastOk = false;
  Preferences q;
  if (!q.begin("baseos", false)) return;
  char ss[33];
  const size_t n = q.getString("w_ssid", ss, sizeof(ss));
  const uint8_t ch = q.getUChar("w_ch", 0);
  uint8_t bs[6];
  const bool haveB = q.getBytes("w_bssid", bs, sizeof(bs)) == sizeof(bs);
  q.end();
  if (n > 0 && ch >= 1 && ch <= 14 && haveB) {
    cpy(s_fastSsid, sizeof(s_fastSsid), ss);
    s_fastCh = ch;
    memcpy(s_fastBssid, bs, 6);
    s_fastOk = true;
  }
}

static void saveFast() {
  uint8_t bs[6];
  const uint8_t* b = WiFi.BSSID();
  if (!b) return;
  memcpy(bs, b, 6);
  const uint8_t ch = (uint8_t)WiFi.channel();
  s_fastBad = false;
  if (s_fastOk && strcmp(s_fastSsid, s_ssid) == 0 && ch == s_fastCh && memcmp(bs, s_fastBssid, 6) == 0) return;   // unchanged: no NVS write
  cpy(s_fastSsid, sizeof(s_fastSsid), s_ssid);
  s_fastCh = ch;
  memcpy(s_fastBssid, bs, 6);
  s_fastOk = true;
  Preferences q;
  if (q.begin("baseos", false)) {
    q.putUChar("w_ch", ch);
    q.putBytes("w_bssid", bs, 6);
    q.end();
  }
}

static void logConnected() {
  const IPAddress ip = WiFi.localIP();
  Serial.printf("[wifi] CONNECTED to \"%s\"  IP %u.%u.%u.%u  RSSI %d dBm  channel %d\n",
                s_ssid, ip[0], ip[1], ip[2], ip[3], (int)WiFi.RSSI(), (int)WiFi.channel());
  notify_push("Wi-Fi connected", s_ssid, NL_OK);

  char pw[64];                                       // current credentials for os_sdk_getConfig()
  if (!wifi_savedPass(s_ssid, pw, sizeof(pw))) pw[0] = '\0';
  Preferences q;
  if (q.begin("baseos", false)) {
    q.putString("w_ssid", s_ssid);
    q.putString("w_pass", pw);
    q.end();
  }
  memset(pw, 0, sizeof(pw));
  saveFast();
}

// ---------------------------------------------------------------------
//  Saved networks (NVS blob "nets" in namespace "wifinet")
// ---------------------------------------------------------------------
static void recountSaved() {
  uint8_t w = 0;                                   // compact: non-empty entries first
  for (uint8_t i = 0; i < WIFI_MAX_SAVED; i++) {
    if (s_saved[i].ssid[0]) {
      if (w != i) s_saved[w] = s_saved[i];
      w++;
    }
  }
  for (uint8_t i = w; i < WIFI_MAX_SAVED; i++) memset(&s_saved[i], 0, sizeof(SavedNet));
  s_savedN = w;
}

static void loadSaved() {
  memset(s_saved, 0, sizeof(s_saved));
  Preferences p;
  if (p.begin("wifinet", false)) {
    if (p.getBytesLength("nets") == sizeof(s_saved)) p.getBytes("nets", s_saved, sizeof(s_saved));
    p.end();
  }
  for (uint8_t i = 0; i < WIFI_MAX_SAVED; i++) {      // force terminators on whatever came out of flash
    s_saved[i].ssid[sizeof(s_saved[i].ssid) - 1] = '\0';
    s_saved[i].pass[sizeof(s_saved[i].pass) - 1] = '\0';
  }
  recountSaved();
}

static void storeSaved() {
  Preferences p;
  if (p.begin("wifinet", false)) {
    p.putBytes("nets", s_saved, sizeof(s_saved));
    p.end();
  }
}

static int findSaved(const char* ssid) {
  for (uint8_t i = 0; i < s_savedN; i++) {
    if (strcmp(s_saved[i].ssid, ssid) == 0) return i;
  }
  return -1;
}

static void saveNetwork(const char* ssid, const char* pass) {
  int idx = findSaved(ssid);
  if (idx < 0) idx = WIFI_MAX_SAVED - 1;               // full: drop the oldest
  for (int i = idx; i > 0; i--) s_saved[i] = s_saved[i - 1];
  memset(&s_saved[0], 0, sizeof(SavedNet));
  cpy(s_saved[0].ssid, sizeof(s_saved[0].ssid), ssid);
  cpy(s_saved[0].pass, sizeof(s_saved[0].pass), pass);
  recountSaved();
  storeSaved();
}

static void printSaved() {
  Serial.printf("[wifi] saved networks: %u\n", (unsigned)s_savedN);
  for (uint8_t i = 0; i < s_savedN; i++) {
    Serial.printf("[wifi]   #%u \"%s\" (password %u chars)\n", (unsigned)(i + 1), s_saved[i].ssid,
                  (unsigned)strlen(s_saved[i].pass));
  }
}

bool wifi_savedPass(const char* ssid, char* out, size_t cap) {
  const int i = findSaved(ssid);
  if (i < 0) return false;
  cpy(out, cap, s_saved[i].pass);
  return true;
}

void wifi_forget(const char* ssid) {
  const int i = findSaved(ssid);
  if (i < 0) return;
  memset(&s_saved[i], 0, sizeof(SavedNet));
  recountSaved();
  storeSaved();
  for (uint8_t k = 0; k < s_netN; k++) {
    if (strcmp(s_nets[k].ssid, ssid) == 0) s_nets[k].saved = false;
  }
  Serial.printf("[wifi] forgot network \"%s\" (%u saved left)\n", ssid, (unsigned)s_savedN);
}

// ---------------------------------------------------------------------
//  Shared-state sync (status bar icons)
// ---------------------------------------------------------------------
static void syncShared() {
  const uint8_t flags = (uint8_t)(((s_enabled && !s_suspended) ? 1 : 0) | (s_cs == WC_CONNECTED ? 2 : 0));
  if (flags == s_lastFlags) return;
  s_lastFlags = flags;
  gShared.wifiEnabled = (flags & 1) ? 1 : 0;
  gShared.wifiConnected = (flags & 2) ? 1 : 0;
  shared_seal();
}

// ---------------------------------------------------------------------
//  Enable / disable
// ---------------------------------------------------------------------
static void radioOn() {
  WiFi.persistent(false);             // never let the Arduino core write credentials to NVS
  const bool ok = WiFi.mode(WIFI_STA);
  WiFi.setMinSecurity(WIFI_AUTH_OPEN);   // accept any AP security level (phone hotspots, WPA/WPA2 mixed)
  WiFi.setAutoReconnect(true);
  Serial.printf("[wifi] radio on (STA mode %s)\n", ok ? "ok" : "FAILED");
}

// One-shot per SEED_VERSION (first boot, after Factory Reset, or after this fix is flashed):
// make sure the default hotspot is among the saved networks, even when older entries exist,
// and switch Wi-Fi on so it auto-connects. The version marker makes it one-shot, so forgetting
// the network later is respected.
static void seedDefaultNetwork() {
  uint8_t seeded = 0;
  Preferences p;
  if (p.begin("wifinet", false)) {
    seeded = p.getUChar("seedv", 0);
    p.end();
  }
  if (seeded >= SEED_VERSION) {
    Serial.println("[wifi] default-network seeding: already done");
    return;
  }

  if (findSaved(WIFI_DEFAULT_SSID) < 0) {
    if (s_savedN >= WIFI_MAX_SAVED) {
      Serial.printf("[wifi] all %u slots used: the oldest saved network (\"%s\") makes room\n",
                    (unsigned)WIFI_MAX_SAVED, s_saved[WIFI_MAX_SAVED - 1].ssid);
    }
    saveNetwork(WIFI_DEFAULT_SSID, WIFI_DEFAULT_PASS);
    settings_setWifi(true);
    Serial.printf("[wifi] seeded default network \"%s\" and switched Wi-Fi on\n", WIFI_DEFAULT_SSID);
  } else {
    Serial.printf("[wifi] default network \"%s\" is already saved\n", WIFI_DEFAULT_SSID);
  }

  Preferences q;
  if (q.begin("wifinet", false)) {
    q.putUChar("seedv", SEED_VERSION);
    q.end();
  }
}

void wifi_begin() {
  WiFi.onEvent(onWifiEvent);
  loadSaved();
  seedDefaultNetwork();
  loadFast();
  s_enabled = settings_get().wifiOn;
  s_cs = WC_IDLE;
  Serial.printf("[wifi] boot: Wi-Fi %s\n", s_enabled ? "ENABLED" : "disabled");
  printSaved();
  if (s_enabled) {
    radioOn();
    s_nextAuto = millis() + 500;
  }
  syncShared();
}

bool wifi_enabled() { return s_enabled; }

void wifi_setEnabled(bool on) {
  if (on == s_enabled) return;
  s_enabled = on;
  settings_setWifi(on);
  Serial.printf("[wifi] Wi-Fi turned %s\n", on ? "ON" : "OFF");
  if (on) {
    if (!s_suspended) {                 // while paused for Bluetooth the radio comes back on resume
      radioOn();
      s_nextAuto = millis() + 500;
    }
  } else {
    if (s_scanning) esp_wifi_scan_stop();
    s_scanning = false;
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);              // frees the Wi-Fi RAM
    s_cs = WC_IDLE;
    s_netN = 0;
    memset(s_pendPass, 0, sizeof(s_pendPass));
  }
  syncShared();
}

bool wifi_suspended() { return s_suspended; }

// Pauses / resumes the radio WITHOUT changing the saved on/off setting. Used by the Bluetooth
// manager: Classic-BT scanning and A2DP audio plus Wi-Fi do not fit in 320 KB of SRAM.
void wifi_setSuspended(bool sus) {
  if (sus == s_suspended) return;
  s_suspended = sus;
  if (s_enabled) {
    if (sus) {
      if (s_scanning) esp_wifi_scan_stop();
      s_scanning = false;
      WiFi.disconnect(true, false);
      WiFi.mode(WIFI_OFF);              // frees the Wi-Fi RAM
      s_cs = WC_IDLE;
      s_netN = 0;
      memset(s_pendPass, 0, sizeof(s_pendPass));
    } else {
      radioOn();
      s_nextAuto = millis() + 1500;
    }
  }
  Serial.printf("[wifi] %s for Bluetooth\n", sus ? "paused" : "resumed");
  syncShared();
}

bool wifi_connected() { return s_cs == WC_CONNECTED; }
const char* wifi_currentSsid() { return s_cs == WC_CONNECTED ? s_ssid : ""; }
int wifi_rssi() { return s_cs == WC_CONNECTED ? WiFi.RSSI() : 0; }

void wifi_disconnect() {
  if (!s_enabled || s_suspended) return;
  WiFi.disconnect(false, false);
  s_cs = WC_IDLE;
  s_nextAuto = millis() + 300000UL;   // do not instantly reconnect behind the user's back
  Serial.println("[wifi] disconnected by the user (auto-connect paused for 5 minutes)");
  syncShared();
}

void wifi_pauseAutoConnect(uint32_t ms) {
  if (ms == 0) {
    s_pauseUntil = 0;
    return;
  }
  s_pauseUntil = millis() + ms;
  if (s_pauseUntil == 0) s_pauseUntil = 1;          // 0 is the "not paused" marker
}

static bool autoPaused(uint32_t now) {
  if (s_pauseUntil == 0) return false;
  if ((int32_t)(now - s_pauseUntil) >= 0) {         // lease ran out
    s_pauseUntil = 0;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------
//  Scanning
// ---------------------------------------------------------------------
static void startScan(bool autoFlag) {
  if (!s_enabled || s_suspended) return;
  if (s_scanning) {
    if (!autoFlag) s_scanAuto = false;              // the UI takes over an automatic scan
    return;
  }
  WiFi.scanDelete();
  const int r = WiFi.scanNetworks(true, false);     // async, no hidden SSIDs
  s_scanning = (r == WIFI_SCAN_RUNNING);
  s_scanAuto = autoFlag;
  s_scanCount++;
  if (s_scanning) Serial.printf("[wifi] scan #%u started (%s)\n", (unsigned)s_scanCount, autoFlag ? "auto-connect" : "requested by the menu");
  else            Serial.printf("[wifi] scan #%u could not start (scanNetworks returned %d)\n", (unsigned)s_scanCount, r);
}

void wifi_scanStart() { startScan(false); }

static void fillNet(WifiNet& n, const char* ssid, int8_t rssi, bool sec) {
  cpy(n.ssid, sizeof(n.ssid), ssid);
  n.rssi = rssi;
  n.secure = sec;
  n.saved = false;
}

// Arduino's scan API hands out SSIDs as String. Each one lives only inside
// one loop iteration here (copied to a char[] and destroyed), and this runs
// once per finished scan, never in the render path.
static void copyScanResults(int n) {
  s_netN = 0;
  for (int i = 0; i < n; i++) {
    const String ss = WiFi.SSID(i);
    const size_t len = ss.length();
    if (len == 0 || len > 32) continue;
    const int8_t rssi = (int8_t)WiFi.RSSI(i);
    const bool sec = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;

    int dup = -1;
    for (uint8_t j = 0; j < s_netN; j++) {
      if (strcmp(s_nets[j].ssid, ss.c_str()) == 0) { dup = j; break; }
    }
    if (dup >= 0) {                                  // same SSID on several APs: keep the strongest
      if (rssi > s_nets[dup].rssi) { s_nets[dup].rssi = rssi; s_nets[dup].secure = sec; }
      continue;
    }
    if (s_netN < WIFI_MAX_SCAN) {
      fillNet(s_nets[s_netN++], ss.c_str(), rssi, sec);
    } else {                                         // table full: replace the weakest if this is stronger
      uint8_t w = 0;
      for (uint8_t j = 1; j < s_netN; j++) {
        if (s_nets[j].rssi < s_nets[w].rssi) w = j;
      }
      if (rssi > s_nets[w].rssi) fillNet(s_nets[w], ss.c_str(), rssi, sec);
    }
  }

  for (uint8_t a = 1; a < s_netN; a++) {             // sort by signal, strongest first
    WifiNet key = s_nets[a];
    int b = a - 1;
    while (b >= 0 && s_nets[b].rssi < key.rssi) { s_nets[b + 1] = s_nets[b]; b--; }
    s_nets[b + 1] = key;
  }
  for (uint8_t k = 0; k < s_netN; k++) s_nets[k].saved = (findSaved(s_nets[k].ssid) >= 0);

  Serial.printf("[wifi] scan #%u finished: %d AP(s) heard, %u unique visible SSID(s)\n",
                (unsigned)s_scanCount, n, (unsigned)s_netN);
  for (uint8_t k = 0; k < s_netN; k++) {
    Serial.printf("[wifi]   %-24s %4d dBm  %s%s\n", s_nets[k].ssid, (int)s_nets[k].rssi,
                  s_nets[k].secure ? "secured" : "open", s_nets[k].saved ? "  [saved]" : "");
  }
}

// Returns -1 while running, -2 on failure / not scanning, else the count.
static int finishScanIfDone() {
  if (!s_scanning) return -2;
  const int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) return -1;
  s_scanning = false;
  if (n < 0) {
    s_netN = 0;
    Serial.printf("[wifi] scan #%u FAILED (scanComplete returned %d)\n", (unsigned)s_scanCount, n);
    return -2;
  }
  copyScanResults(n);
  WiFi.scanDelete();                                 // release the driver's result memory
  return s_netN;
}

int wifi_scanPoll() { return finishScanIfDone(); }
uint8_t wifi_netCount() { return s_netN; }

const WifiNet& wifi_net(uint8_t i) {
  static const WifiNet empty = {"", 0, false, false};
  return i < s_netN ? s_nets[i] : empty;
}

// ---------------------------------------------------------------------
//  Connecting
// ---------------------------------------------------------------------
void wifi_connect(const char* ssid, const char* pass, bool saveOnSuccess) {
  if (!ssid || !ssid[0]) return;
  if (s_suspended) return;                           // radio paused for Bluetooth
  if (!s_enabled) wifi_setEnabled(true);
  if (s_scanning) {                                  // a scan and a connect cannot overlap
    esp_wifi_scan_stop();
    s_scanning = false;
  }
  cpy(s_ssid, sizeof(s_ssid), ssid);
  cpy(s_pendPass, sizeof(s_pendPass), pass);
  s_saveOnOk = saveOnSuccess;
  s_fail[0] = '\0';

  s_attempt++;
  Serial.printf("[wifi] attempt %u: connecting to \"%s\" (%s, %u-char password)\n", (unsigned)s_attempt, s_ssid,
                findSaved(s_ssid) >= 0 ? "saved" : "not saved", (unsigned)strlen(s_pendPass));

  if (WiFi.status() == WL_CONNECTED) WiFi.disconnect(false, false);   // only needed when switching networks
  s_evAtStart = s_evCount;                           // only disconnect events after this point count as failures
  s_lastStatus = -1;
  s_useFast = s_fastOk && !s_fastBad && strcmp(s_ssid, s_fastSsid) == 0;
  if (s_useFast) {
    Serial.printf("[wifi] fast connect: channel %u, BSSID %02X:%02X:%02X:%02X:%02X:%02X (no scan)\n", (unsigned)s_fastCh,
                  s_fastBssid[0], s_fastBssid[1], s_fastBssid[2], s_fastBssid[3], s_fastBssid[4], s_fastBssid[5]);
    WiFi.begin(s_ssid, s_pendPass[0] ? s_pendPass : nullptr, (int32_t)s_fastCh, s_fastBssid, true);
  } else {
    WiFi.begin(s_ssid, s_pendPass[0] ? s_pendPass : nullptr);
  }
  s_cs = WC_CONNECTING;
  s_connStart = millis();
  syncShared();
}

void wifi_cancelConnect() {
  if (s_cs == WC_CONNECTING) WiFi.disconnect(false, false);
  s_cs = WC_IDLE;
  memset(s_pendPass, 0, sizeof(s_pendPass));
  s_nextAuto = millis() + autoDelay();
  Serial.println("[wifi] connect cancelled");
  syncShared();
}

WifiConnState wifi_connState() { return s_cs; }
const char* wifi_failReason() { return s_fail; }

static void failConnect(uint32_t now, const char* why) {
  if (s_useFast) {                                   // the cached channel / BSSID did not work: one normal attempt, right away
    s_useFast = false;
    s_fastBad = true;
    Serial.printf("[wifi] fast connect failed (%s): retrying with a full scan\n", why);
    WiFi.disconnect(false, false);                   // cleanly stop the stalled fast-connect before WiFi.begin()
    delay(20);
    char pw[64];
    cpy(pw, sizeof(pw), s_pendPass);
    wifi_connect(s_ssid, pw, s_saveOnOk);
    memset(pw, 0, sizeof(pw));
    return;
  }
  cpy(s_fail, sizeof(s_fail), why);
  s_cs = WC_FAILED;
  s_failAt = now;
  if (s_failStreak < 255) s_failStreak++;
  s_nextAuto = now + autoDelay();
  memset(s_pendPass, 0, sizeof(s_pendPass));
  WiFi.disconnect(false, false);                     // stop the stack from retrying the failed network in the background
  Serial.printf("[wifi] attempt %u FAILED: %s | status=%s | last reason=%u %s | next try in %lu s\n",
                (unsigned)s_attempt, why, statusName((int)WiFi.status()), (unsigned)s_evReason,
                reasonName(s_evReason), (unsigned long)(autoDelay() / 1000UL));
}

// After an automatic scan: connect to the strongest saved network that is in range. If none is,
// but the default hotspot is still saved, try it directly: a phone hotspot that sleeps or answers
// late can be missing from a scan yet still answer a directed connect request.
static void connectBestSaved(uint32_t now) {
  for (uint8_t i = 0; i < s_netN; i++) {             // list is sorted strongest first
    char pw[64];
    if (wifi_savedPass(s_nets[i].ssid, pw, sizeof(pw))) {
      Serial.printf("[wifi] scan matched saved network \"%s\" (%d dBm)\n", s_nets[i].ssid, (int)s_nets[i].rssi);
      wifi_connect(s_nets[i].ssid, pw, false);
      memset(pw, 0, sizeof(pw));
      return;
    }
  }
  Serial.printf("[wifi] none of the %u saved network(s) was heard in the scan\n", (unsigned)s_savedN);

  const int d = findSaved(WIFI_DEFAULT_SSID);
  if (d >= 0) {
    Serial.printf("[wifi] trying \"%s\" directly anyway (hotspot may be asleep or hidden)\n", WIFI_DEFAULT_SSID);
    char pw[64];
    cpy(pw, sizeof(pw), s_saved[d].pass);
    wifi_connect(WIFI_DEFAULT_SSID, pw, false);
    memset(pw, 0, sizeof(pw));
    return;
  }
  s_nextAuto = now + autoDelay();
}

// ---------------------------------------------------------------------
//  Per-loop work
// ---------------------------------------------------------------------
void wifi_update(uint32_t now) {
  if (s_enabled && !s_suspended) {
    const bool paused = autoPaused(now);

    // Disconnect reasons reported by the Wi-Fi stack (at most one log line per 0.8 s)
    if (s_evCount != s_evLogged) {
      s_evLogged = s_evCount;
      if ((uint32_t)(millis() - s_evLoggedAt) > 800) {
        s_evLoggedAt = now;
        Serial.printf("[wifi] stack reports disconnect: reason %u %s\n", (unsigned)s_evReason, reasonName(s_evReason));
      }
    }

    // Automatic scan (started by us) finished?
    if (s_scanning && s_scanAuto) {
      const int r = finishScanIfDone();
      if (r >= 0) {
        if (paused) s_nextAuto = now + 2000;            // user is typing a password: do not connect now
        else        connectBestSaved(now);
      } else if (r == -2) {
        s_nextAuto = now + autoDelay();
      }
    }

    if (s_cs == WC_CONNECTING) {
      const wl_status_t st = WiFi.status();
      if ((int)st != s_lastStatus) {
        s_lastStatus = (int)st;
        Serial.printf("[wifi] status -> %s (%d)\n", statusName((int)st), (int)st);
      }
      const bool stackSawFailure = (s_evCount != s_evAtStart);   // ignore stale status left over from an earlier attempt
      if (st == WL_CONNECTED) {
        s_cs = WC_CONNECTED;
        s_failStreak = 0;
        if (s_saveOnOk && s_pendPass[0] != '\0') saveNetwork(s_ssid, s_pendPass);
        memset(s_pendPass, 0, sizeof(s_pendPass));
        logConnected();
        time_onWifiConnected();
      } else if (st == WL_NO_SSID_AVAIL && stackSawFailure) {
        failConnect(now, "Network not found");
      } else if (st == WL_CONNECT_FAILED && stackSawFailure) {
        failConnect(now, "Wrong password?");
      } else if ((uint32_t)(millis() - s_connStart) > (s_useFast ? FAST_CONNECT_TIMEOUT_MS : WIFI_CONNECT_TIMEOUT_MS)) {   // millis(), not loop-start "now": s_connStart can be newer
        failConnect(now, "Timed out");
      }
    } else if (s_cs == WC_CONNECTED) {
      if (WiFi.status() != WL_CONNECTED) {           // link dropped (the stack may bring it back)
        s_cs = WC_IDLE;
        s_nextAuto = now + 3000;
        Serial.printf("[wifi] link lost (status %s)\n", statusName((int)WiFi.status()));
        notify_push("Wi-Fi disconnected", s_ssid, NL_WARN);
      }
    } else if (s_cs == WC_IDLE) {
      if (WiFi.status() == WL_CONNECTED) {           // stack auto-reconnected on its own
        s_cs = WC_CONNECTED;
        s_failStreak = 0;
        logConnected();
        time_onWifiConnected();
      }
    } else if (s_cs == WC_FAILED) {
      if ((uint32_t)(millis() - s_failAt) > 3000) s_cs = WC_IDLE;   // UI has had time to read it
    }

    // Auto-connect to a saved network when idle.
    if (s_cs == WC_IDLE && !s_scanning && !paused && s_savedN > 0 && (int32_t)(now - s_nextAuto) >= 0) {
      bool started = false;
      if (s_fastOk && !s_fastBad && !s_fastBootTried) {  // first attempt after boot: straight to the cached channel / BSSID
        s_fastBootTried = true;
        char pw[64];
        if (findSaved(s_fastSsid) >= 0 && wifi_savedPass(s_fastSsid, pw, sizeof(pw))) {
          wifi_connect(s_fastSsid, pw, false);
          started = (s_cs == WC_CONNECTING);
        }
        memset(pw, 0, sizeof(pw));
      }
      if (!started) {
        startScan(true);
        if (!s_scanning) s_nextAuto = now + autoDelay();   // could not start: back off
      }
    }

    // Heartbeat while not connected: one line every 10 s so Serial always shows what Wi-Fi is doing.
    if (s_cs != WC_CONNECTED && (uint32_t)(millis() - s_lastNote) >= 10000) {
      s_lastNote = now;
      const int32_t wait = (int32_t)(s_nextAuto - now);
      Serial.printf("[wifi] not connected: state=%s status=%s saved=%u scanning=%s%s next-auto-try=%s\n",
                    csName(s_cs), statusName((int)WiFi.status()), (unsigned)s_savedN, s_scanning ? "yes" : "no",
                    paused ? " (paused: password screen)" : "", wait > 0 ? "later" : "now");
    }
  }
  syncShared();
}
#endif  // BASEOS_NET
