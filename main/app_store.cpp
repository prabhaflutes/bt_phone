#include <SD.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <strings.h>
#include <stdlib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include "app_store.h"
#include "app_map.h"
#include "notify.h"
#include "app_loader.h"
#include "app_launcher.h"
#include "app_registry.h"
#include "sys_ctrl.h"
#include "app_image.h"
#include "busy_pump.h"
#include "sd_storage.h"
#include "wifi_manager.h"

// ---------------------------------------------------------------------
//  Types and state
// ---------------------------------------------------------------------
enum AppStatus : uint8_t { AS_INSTALL, AS_UPDATE, AS_INSTALLED };
enum MenuId : uint8_t { SM_INSTALL = 1, SM_UNINSTALL, SM_REFRESH };
enum ConfKind : uint8_t { CK_NONE, CK_UNINSTALL1, CK_UNINSTALL2 };

struct StoreApp {
  char     name[24];
  char     file[40];        // e.g. "map.bin"; validated, no path separators
  char     ver[12];
  char     url[192];
  uint32_t size;            // 0 = not given in the manifest
  uint32_t crc;
  bool     hasCrc;
  uint8_t  status;
};

static constexpr size_t   BUF_SIZE = 6144;       // supports 32+ apps in apps.json
static constexpr uint8_t  VISIBLE_ROWS = 5;
static constexpr int16_t  ROW_H = 34;
static constexpr int16_t  LIST_Y = 46;

static StoreApp  s_apps[APP_STORE_MAX_APPS];
static uint8_t   s_n = 0;
static int16_t   s_sel = 0, s_top = 0;

static bool      s_fetched = false;
static uint32_t  s_fetchedAt = 0;
static bool      s_fetchPending = false;
static char      s_err[44] = "";

static UiConfirm s_conf;
static ConfKind  s_ck = CK_NONE;
static char      s_target[40];                   // file being uninstalled
static UiMenu    s_menu;

// Busy overlay (drawn by store_draw while a blocking operation runs)
static uint8_t   s_busyKind = 0;                 // 0 idle, 1 fetching list, 2 downloading
static char      s_busyTitle[24] = "";
static char      s_busyMsg[40] = "";
static int       s_busyPct = -1;

// Non-blocking Core 0 manifest refresh + SD cache (/apps/_store.json)
#define STORE_CACHE_PATH APPS_DIR "/_store.json"
enum BgState : uint8_t { BG_IDLE = 0, BG_RUNNING = 1, BG_OK = 2, BG_ERR = 3 };
static char*            s_bgBuf = nullptr;
static size_t           s_bgLen = 0;
static char             s_bgErr[44] = "";
static volatile uint8_t s_bgState = BG_IDLE;
static bool             s_bgUserReq = false;          // true when user pressed MENU -> Refresh / RETRY
static uint32_t         s_wifiUpAt = 0;
static bool             s_prefetched = false;
static uint32_t         s_bgAnimAt = 0;

static void setBusy(uint8_t kind, const char* title, const char* msg, int pct) {
  s_busyKind = kind;
  ui_copy(s_busyTitle, sizeof(s_busyTitle), title);
  ui_copy(s_busyMsg, sizeof(s_busyMsg), msg);
  s_busyPct = pct;
}

static void clearBusy() { s_busyKind = 0; }

bool store_busy() { return s_busyKind != 0; }
bool store_bgBusy() { return s_bgState == BG_RUNNING; }

// ---------------------------------------------------------------------
//  Small helpers
// ---------------------------------------------------------------------
static bool isBappFile(const char* f) {
  const size_t n = strlen(f);
  return n > 5 && strcasecmp(f + n - 5, ".bapp") == 0;
}

static size_t extLen(const char* f) {
  return isBappFile(f) ? 5 : 4;
}

static bool validFileName(const char* f) {
  const size_t n = strlen(f);
  if (n < 5 || n >= sizeof(((StoreApp*)0)->file)) return false;
  const bool okExt = (n > 4 && strcasecmp(f + n - 4, ".bin") == 0) || isBappFile(f);
  if (!okExt) return false;
  if (f[0] == '.' || strstr(f, "..")) return false;
  for (size_t i = 0; i < n; i++) {
    const char c = f[i];
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

// "/apps/<file>" (tmp = false) or "/apps/<base>.tmp" (tmp = true). false if it would not fit.
static bool appPath(char* out, size_t cap, const char* file, bool tmp) {
  int n;
  if (tmp) n = snprintf(out, cap, APPS_DIR "/%.*s.tmp", (int)(strlen(file) - extLen(file)), file);
  else     n = snprintf(out, cap, APPS_DIR "/%s", file);
  return n > 0 && (size_t)n < cap;
}

static bool appOldPath(char* out, size_t cap, const char* file) {
  const int n = snprintf(out, cap, APPS_DIR "/%.*s.old", (int)(strlen(file) - extLen(file)), file);
  return n > 0 && (size_t)n < cap;
}

static void fmtSize(uint32_t bytes, char* out, size_t cap) {
  if (bytes == 0) { ui_copy(out, cap, "-"); return; }
  const uint32_t kb = (bytes >> 10) + ((bytes & 1023u) ? 1u : 0u);
  if (kb >= 1000u) {
    const uint32_t mb10 = (uint32_t)(((uint64_t)bytes * 10 + 524288ULL) >> 20);
    snprintf(out, cap, "%lu.%lu MB", (unsigned long)(mb10 / 10), (unsigned long)(mb10 % 10));
  } else {
    snprintf(out, cap, "%lu KB", (unsigned long)kb);
  }
}

// ---------------------------------------------------------------------
//  Installed-version records (NVS "appver", key = CRC32 of the file name)
// ---------------------------------------------------------------------
static void verKey(const char* file, char* key9) {
  snprintf(key9, 9, "%08lX", (unsigned long)crc32_buf(file, strlen(file)));
}

static bool verRead(const char* file, char* out, size_t cap) {
  Preferences p;
  if (!p.begin("appver", false)) return false;
  char key[9];
  verKey(file, key);
  char tmp[12];
  memset(tmp, 0, sizeof(tmp));
  const size_t n = p.getBytes(key, tmp, sizeof(tmp));
  p.end();
  if (n == 0) return false;
  tmp[sizeof(tmp) - 1] = '\0';
  ui_copy(out, cap, tmp);
  return true;
}

static void verWrite(const char* file, const char* ver) {
  Preferences p;
  if (!p.begin("appver", false)) return;
  char key[9];
  verKey(file, key);
  char tmp[12];
  memset(tmp, 0, sizeof(tmp));
  ui_copy(tmp, sizeof(tmp), ver);
  p.putBytes(key, tmp, sizeof(tmp));
  p.end();
}

static void verClear(const char* file) {
  Preferences p;
  if (!p.begin("appver", false)) return;
  char key[9];
  verKey(file, key);
  p.remove(key);
  p.end();
}

static void refreshStatuses() {
  for (uint8_t i = 0; i < s_n; i++) {
    StoreApp& a = s_apps[i];
    a.status = AS_INSTALL;
    if (!sd_ready()) continue;
    char path[56];
    if (!appPath(path, sizeof(path), a.file, false) || !SD.exists(path)) continue;

    char v[12];
    if (verRead(a.file, v, sizeof(v))) {
      a.status = (strcmp(v, a.ver) == 0) ? AS_INSTALLED : AS_UPDATE;
    } else {                                           // copied by hand: compare sizes
      size_t sz = 0;
      File f = SD.open(path, FILE_READ);
      if (f) { sz = f.size(); f.close(); }
      a.status = (a.size == 0 || sz == a.size) ? AS_INSTALLED : AS_UPDATE;
    }
  }
}

// ---------------------------------------------------------------------
//  Minimal JSON reader (fixed buffers, no heap)
// ---------------------------------------------------------------------
struct Json { const char* p; const char* e; };

static void jws(Json& j) {
  while (j.p < j.e && (*j.p == ' ' || *j.p == '\t' || *j.p == '\r' || *j.p == '\n')) j.p++;
}

static bool jlit(Json& j, char ch) {
  jws(j);
  if (j.p < j.e && *j.p == ch) { j.p++; return true; }
  return false;
}

// "text" -> out (truncated to cap). out may be NULL to just skip the string.
static bool jstr(Json& j, char* out, size_t cap) {
  jws(j);
  if (j.p >= j.e || *j.p != '"') return false;
  j.p++;
  size_t o = 0;
  while (j.p < j.e && *j.p != '"') {
    char ch = *j.p++;
    if (ch == '\\') {
      if (j.p >= j.e) return false;
      const char x = *j.p++;
      switch (x) {
        case 'n': ch = '\n'; break;
        case 't': ch = '\t'; break;
        case 'r': ch = '\r'; break;
        case 'u': if (j.e - j.p >= 4) j.p += 4; ch = '?'; break;
        default:  ch = x; break;
      }
    }
    if (out && o + 1 < cap) out[o++] = ch;
  }
  if (j.p >= j.e) return false;
  j.p++;                                             // closing quote
  if (out && cap) out[o] = '\0';
  return true;
}

static bool jnum(Json& j, uint32_t& v) {              // unsigned integer; any fraction is ignored
  jws(j);
  if (j.p >= j.e || *j.p < '0' || *j.p > '9') return false;
  uint64_t acc = 0;
  while (j.p < j.e && *j.p >= '0' && *j.p <= '9') {
    acc = acc * 10 + (uint64_t)(*j.p - '0');
    if (acc > 0xFFFFFFFFULL) acc = 0xFFFFFFFFULL;
    j.p++;
  }
  if (j.p < j.e && *j.p == '.') {
    j.p++;
    while (j.p < j.e && *j.p >= '0' && *j.p <= '9') j.p++;
  }
  v = (uint32_t)acc;
  return true;
}

static bool jskip(Json& j, int depth) {
  jws(j);
  if (j.p >= j.e || depth > 8) return false;
  const char c = *j.p;
  if (c == '"') return jstr(j, nullptr, 0);
  if (c == '{') {
    j.p++;
    if (jlit(j, '}')) return true;
    for (;;) {
      if (!jstr(j, nullptr, 0) || !jlit(j, ':') || !jskip(j, depth + 1)) return false;
      if (jlit(j, ',')) continue;
      return jlit(j, '}');
    }
  }
  if (c == '[') {
    j.p++;
    if (jlit(j, ']')) return true;
    for (;;) {
      if (!jskip(j, depth + 1)) return false;
      if (jlit(j, ',')) continue;
      return jlit(j, ']');
    }
  }
  const char* start = j.p;                             // number / true / false / null
  while (j.p < j.e && *j.p != ',' && *j.p != '}' && *j.p != ']' && *j.p != ' ' && *j.p != '\n' &&
         *j.p != '\r' && *j.p != '\t') j.p++;
  return j.p > start;
}

static bool jstrOrSkip(Json& j, char* out, size_t cap) {
  jws(j);
  if (j.p < j.e && *j.p == '"') return jstr(j, out, cap);
  return jskip(j, 0);
}

static bool parseApp(Json& j, StoreApp& a) {
  memset(&a, 0, sizeof(a));
  if (!jlit(j, '{')) return false;
  if (jlit(j, '}')) return true;
  for (;;) {
    char key[16];
    if (!jstr(j, key, sizeof(key)) || !jlit(j, ':')) return false;
    jws(j);
    if (!strcmp(key, "name"))         { if (!jstrOrSkip(j, a.name, sizeof(a.name))) return false; }
    else if (!strcmp(key, "file"))    { if (!jstrOrSkip(j, a.file, sizeof(a.file))) return false; }
    else if (!strcmp(key, "url"))     { if (!jstrOrSkip(j, a.url, sizeof(a.url))) return false; }
    else if (!strcmp(key, "version") || !strcmp(key, "ver")) {
      if (j.p < j.e && *j.p == '"') { if (!jstr(j, a.ver, sizeof(a.ver))) return false; }
      else { uint32_t v; if (!jnum(j, v)) return false; snprintf(a.ver, sizeof(a.ver), "%lu", (unsigned long)v); }
    }
    else if (!strcmp(key, "size"))    { uint32_t v; if (!jnum(j, v)) return false; a.size = v; }
    else if (!strcmp(key, "crc32") || !strcmp(key, "crc")) {
      if (j.p < j.e && *j.p == '"') {
        char h[16];
        if (!jstr(j, h, sizeof(h))) return false;
        if (h[0]) { a.crc = (uint32_t)strtoul(h, nullptr, 16); a.hasCrc = true; }
      } else {
        uint32_t v;
        if (!jnum(j, v)) return false;
        a.crc = v;
        a.hasCrc = true;
      }
    }
    else if (!jskip(j, 0)) return false;

    if (jlit(j, ',')) continue;
    return jlit(j, '}');
  }
}

static void addApp(StoreApp& a) {
  if (s_n >= APP_STORE_MAX_APPS) return;
  if (!validFileName(a.file)) return;                  // also blocks path tricks like "../x.bin"
  for (uint8_t i = 0; i < s_n; i++) {
    if (strcasecmp(s_apps[i].file, a.file) == 0) return;
  }
  if (a.name[0] == '\0') {                             // no name given: use the file name
    ui_copy(a.name, sizeof(a.name), a.file);
    char* d = strrchr(a.name, '.'); if (d) *d = '\0';
  }
  if (a.ver[0] == '\0') ui_copy(a.ver, sizeof(a.ver), "-");
  if (a.url[0] == '\0') {                              // default: same folder as the manifest
    const char* base = APP_STORE_MANIFEST_URL;
    const char* slash = strrchr(base, '/');
    const size_t bl = slash ? (size_t)(slash - base) + 1 : 0;
    if (bl + strlen(a.file) >= sizeof(a.url)) return;
    memcpy(a.url, base, bl);
    strcpy(a.url + bl, a.file);
  }
  if (strncasecmp(a.url, "http://", 7) != 0 && strncasecmp(a.url, "https://", 8) != 0) return;
  s_apps[s_n++] = a;
}

static bool parseManifest(const char* buf, size_t len) {
  if (!buf) return false;
  Json j = {buf, buf + len};
  s_n = 0;
  if (!jlit(j, '{')) return false;
  bool sawApps = false;
  for (;;) {
    char key[12];
    if (!jstr(j, key, sizeof(key)) || !jlit(j, ':')) return false;
    if (!strcmp(key, "apps")) {
      sawApps = true;
      if (!jlit(j, '[')) return false;
      if (!jlit(j, ']')) {
        for (;;) {
          StoreApp a;
          if (!parseApp(j, a)) return false;
          addApp(a);
          if (jlit(j, ',')) continue;
          if (jlit(j, ']')) break;
          return false;
        }
      }
    } else if (!jskip(j, 0)) {
      return false;
    }
    if (jlit(j, ',')) continue;
    if (jlit(j, '}')) break;
    return false;
  }
  return sawApps;
}

// ---------------------------------------------------------------------
//  HTTP helpers
// ---------------------------------------------------------------------
static bool isHttps(const char* url) { return strncasecmp(url, "https://", 8) == 0; }

// TLS certificates are NOT verified (setInsecure): app images are only protected by the
// size / image-header / CRC32 checks. See the Part 4 notes.
static WiFiClient* pickClient(const char* url, WiFiClientSecure& sec, WiFiClient& plain) {
  if (isHttps(url)) {
    sec.setInsecure();
    return &sec;
  }
  return &plain;
}

static bool lowMemoryForTls() {
  return ESP.getFreeHeap() < 60000;
}

// ---------------------------------------------------------------------
//  SD manifest cache (/apps/_store.json) + Core 0 background HTTPS fetch
// ---------------------------------------------------------------------
static void saveCachedManifest(const uint8_t* data, size_t len) {
  if (!sd_ready() || !data || len == 0 || len >= BUF_SIZE) return;
  if (!SD.exists(APPS_DIR)) SD.mkdir(APPS_DIR);
  SD.remove(STORE_CACHE_PATH);
  File f = SD.open(STORE_CACHE_PATH, FILE_WRITE);
  if (!f) return;
  f.write(data, len);
  f.close();
}

static bool loadCachedManifest() {
  if (!sd_ready()) return false;
  File f = SD.open(STORE_CACHE_PATH, FILE_READ);
  if (!f || f.isDirectory()) { if (f) f.close(); return false; }
  const size_t sz = f.size();
  if (sz == 0 || sz >= BUF_SIZE) { f.close(); return false; }
  char* tmp = reinterpret_cast<char*>(malloc(sz + 1));
  if (!tmp) { f.close(); return false; }
  const size_t r = f.read(reinterpret_cast<uint8_t*>(tmp), sz);
  f.close();
  if (r == 0) { free(tmp); return false; }
  tmp[r] = '\0';
  const bool parsed = parseManifest(tmp, r);
  free(tmp);
  if (!parsed) {
    s_n = 0;
    return false;
  }
  refreshStatuses();
  return s_n > 0;
}

static void bgFetchTask(void* arg) {
  (void)arg;
  s_bgLen = 0;
  s_bgErr[0] = '\0';
  bool ok = false;

  if (strstr(APP_STORE_MANIFEST_URL, "YOUR-PROJECT")) {
    ui_copy(s_bgErr, sizeof(s_bgErr), "Set APP_STORE_MANIFEST_URL");
  } else if (WiFi.status() != WL_CONNECTED) {
    ui_copy(s_bgErr, sizeof(s_bgErr), "Wi-Fi not connected");
  } else if (isHttps(APP_STORE_MANIFEST_URL) && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 34UL * 1024UL) {
    ui_copy(s_bgErr, sizeof(s_bgErr), "Low memory for TLS");
  } else {
    WiFiClientSecure sec;
    WiFiClient plain;
    WiFiClient* cl = pickClient(APP_STORE_MANIFEST_URL, sec, plain);
    HTTPClient http;
    http.setConnectTimeout(APP_STORE_HTTP_TIMEOUT_MS);
    http.setTimeout(APP_STORE_HTTP_TIMEOUT_MS);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(*cl, APP_STORE_MANIFEST_URL)) {
      ui_copy(s_bgErr, sizeof(s_bgErr), "Bad manifest URL");
    } else {
      const int code = http.GET();
      if (code == 200) {
        WiFiClient* st = http.getStreamPtr();
        uint32_t last = millis();
        bool overflow = false;
        while (http.connected() || st->available() > 0) {
          const size_t av = st->available();
          if (av > 0) {
            size_t space = (BUF_SIZE - 1) - s_bgLen;
            if (space == 0) { overflow = true; break; }
            size_t want = av > space ? space : av;
            if (want > 512) want = 512;
            const int r = st->readBytes((uint8_t*)(s_bgBuf + s_bgLen), want);
            if (r > 0) { s_bgLen += (size_t)r; last = millis(); }
          } else {
            if (!http.connected() || (uint32_t)(millis() - last) > 2500) break;
            vTaskDelay(pdMS_TO_TICKS(5));
          }
        }
        if (overflow)       ui_copy(s_bgErr, sizeof(s_bgErr), "Manifest too large");
        else if (s_bgLen == 0) ui_copy(s_bgErr, sizeof(s_bgErr), "Empty manifest");
        else                ok = true;
      } else if (code > 0) {
        snprintf(s_bgErr, sizeof(s_bgErr), "Server replied %d", code);
      } else {
        ui_copy(s_bgErr, sizeof(s_bgErr), "Connection failed");
      }
      http.end();
    }
  }

  s_bgState = ok ? BG_OK : BG_ERR;
  vTaskDelete(nullptr);
}

static bool startBgFetch(bool userRequested) {
  if (s_bgState == BG_RUNNING) return true;
  if (!wifi_connected()) return false;
  if (map_busy()) { if (userRequested) ui_toast("Network busy, retry", Theme::WARN, 1800); return false; }
  if (isHttps(APP_STORE_MANIFEST_URL) && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 36UL * 1024UL) {
    if (userRequested) ui_toast("Low RAM - try again", Theme::WARN, 2000);
    return false;
  }
  if (!s_bgBuf) {
    s_bgBuf = reinterpret_cast<char*>(malloc(BUF_SIZE));
    if (!s_bgBuf) {
      if (userRequested) ui_toast("Low RAM", Theme::WARN, 1800);
      return false;
    }
  }
  s_bgUserReq = userRequested;
  s_bgState = BG_RUNNING;
  s_bgAnimAt = millis();
  if (xTaskCreatePinnedToCore(bgFetchTask, "store_bg", 10240, nullptr, 1, nullptr, 0) != pdPASS) {
    free(s_bgBuf);
    s_bgBuf = nullptr;
    s_bgState = BG_IDLE;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------
//  Download to /apps/<name>.tmp, verify, swap in
// ---------------------------------------------------------------------
class FileSink : public Stream {
 public:
  File     f;
  uint32_t crc = 0xFFFFFFFFUL;
  uint32_t got = 0;
  uint32_t total = 0;
  uint8_t  hdr[16];
  uint8_t  hdrFill = 0;
  size_t   fill = 0;
  bool     cancelled = false;
  bool     failed = false;
  int      lastPct = -2;
  static constexpr size_t SINK_BUF = 2048;
  uint8_t* buf = nullptr;
  char     label[24];

  void initBuf() { if (!buf) buf = reinterpret_cast<uint8_t*>(malloc(SINK_BUF)); }
  void freeBuf() { if (buf) { free(buf); buf = nullptr; } fill = 0; }
  ~FileSink() { freeBuf(); }

  using Print::write;
  size_t write(uint8_t b) override { return write(&b, 1); }

  size_t write(const uint8_t* data, size_t size) override {
    if (cancelled || failed) return 0;
    for (size_t i = 0; i < size && hdrFill < sizeof(hdr); i++) hdr[hdrFill++] = data[i];
    crc = crc32_update(crc, data, size);

    if (!buf) {
      if (f.write(data, size) != size) { failed = true; return 0; }
    } else {
      size_t off = 0;
      while (off < size) {                               // collect into 2 KB blocks: far fewer SD writes
        size_t n = SINK_BUF - fill;
        if (n > size - off) n = size - off;
        memcpy(buf + fill, data + off, n);
        fill += n;
        off += n;
        if (fill == SINK_BUF && !flushBuf()) { failed = true; return 0; }
      }
    }
    got += (uint32_t)size;
    updateProgress();
    if (busy_pump(false)) { cancelled = true; return 0; }   // BACK pressed
    return size;
  }

  bool flushBuf() {
    if (fill == 0) return true;
    if (!buf) { fill = 0; return false; }
    const size_t w = f.write(buf, fill);
    const bool ok = (w == fill);
    fill = 0;
    return ok;
  }

  void updateProgress() {
    const int pct = total ? (int)(((uint64_t)got * 100) / total) : -1;
    if (pct == lastPct) return;
    lastPct = pct;
    char msg[48];
    if (total) snprintf(msg, sizeof(msg), "%.16s %lu/%lu KB", label, (unsigned long)(got >> 10), (unsigned long)(total >> 10));
    else       snprintf(msg, sizeof(msg), "%.20s %lu KB", label, (unsigned long)(got >> 10));
    setBusy(2, "Downloading", msg, pct > 100 ? 100 : pct);
  }

  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
};

static bool commitFile(const char* file, const char* tmp, const char* fin, char* err, size_t cap) {
  char old[56];
  if (!appOldPath(old, sizeof(old), file)) { ui_copy(err, cap, "Name too long"); return false; }
  const bool had = SD.exists(fin);
  if (had) {
    if (SD.exists(old)) SD.remove(old);
    if (!SD.rename(fin, old)) { ui_copy(err, cap, "Cannot replace old file"); return false; }
  }
  if (!SD.rename(tmp, fin)) {
    if (had) SD.rename(old, fin);                       // put the previous version back
    ui_copy(err, cap, "Cannot save file");
    return false;
  }
  if (had) SD.remove(old);
  return true;
}

static bool downloadApp(const StoreApp& a, char* err, size_t cap) {
  err[0] = '\0';
  if (!sd_ready()) { ui_copy(err, cap, "No SD card"); return false; }
  if (!wifi_connected()) { ui_copy(err, cap, "Wi-Fi not connected"); return false; }
  if (isHttps(a.url) && lowMemoryForTls()) { ui_copy(err, cap, "Low memory - turn Bluetooth off"); return false; }

  char tmp[56], fin[56];
  if (!appPath(fin, sizeof(fin), a.file, false) || !appPath(tmp, sizeof(tmp), a.file, true)) {
    ui_copy(err, cap, "Name too long");
    return false;
  }
  if (!SD.exists(APPS_DIR)) SD.mkdir(APPS_DIR);
  if (SD.exists(tmp)) SD.remove(tmp);

  FileSink sink;
  ui_copy(sink.label, sizeof(sink.label), a.name);
  sink.total = a.size;
  sink.f = SD.open(tmp, FILE_WRITE);
  if (!sink.f) {
    if (!sd_probe()) sd_markLost();
    ui_copy(err, cap, "Cannot create file on SD");
    return false;
  }

  setBusy(2, "Downloading", "Connecting...", -1);
  busy_pump(true);

  bool ok = false;
  {
    WiFiClientSecure sec;
    WiFiClient plain;
    WiFiClient* cl = pickClient(a.url, sec, plain);
    HTTPClient http;
    http.setConnectTimeout(APP_STORE_HTTP_TIMEOUT_MS);
    http.setTimeout(APP_STORE_HTTP_TIMEOUT_MS);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(*cl, a.url)) {
      ui_copy(err, cap, "Bad download URL");
    } else {
      const int code = http.GET();
      if (code != 200) {
        if (code > 0) snprintf(err, cap, "Server replied %d", code);
        else          ui_copy(err, cap, "Connection failed");
      } else {
        const int len = http.getSize();
        if (len > 0 && a.size && (uint32_t)len != a.size) {
          ui_copy(err, cap, "Size differs from manifest");
        } else {
          if (len > 0) sink.total = (uint32_t)len;
          sink.initBuf();
          const int r = http.writeToStream(&sink);
          if (sink.cancelled)      ui_copy(err, cap, "Cancelled");
          else if (sink.failed)    ui_copy(err, cap, "SD write error");
          else if (r < 0)          ui_copy(err, cap, "Download interrupted");
          else                     ok = true;
        }
      }
      http.end();
    }
  }

  if (ok && !sink.flushBuf()) { ok = false; ui_copy(err, cap, "SD write error"); }
  sink.freeBuf();
  sink.f.close();

  if (ok) {                                             // verify before the file may become a .bin
    const char* why = nullptr;
    if (sink.got == 0)                                   { ok = false; ui_copy(err, cap, "Empty download"); }
    else if (a.size && sink.got != a.size)               { ok = false; ui_copy(err, cap, "Size mismatch"); }
    else if (isBappFile(a.file)) {
      if (sink.got > BAPP_MAX_BYTES) { ok = false; ui_copy(err, cap, "App too big (max 16 KB)"); }
    }
    else if (!app_image_header_ok(sink.hdr, sink.hdrFill, &why)) { ok = false; ui_copy(err, cap, why ? why : "Bad image"); }
    else if (a.hasCrc && ~sink.crc != a.crc)             { ok = false; ui_copy(err, cap, "CRC32 mismatch"); }
  }

  if (ok) ok = commitFile(a.file, tmp, fin, err, cap);
  if (!ok) {
    if (SD.exists(tmp)) SD.remove(tmp);
    if (!err[0]) ui_copy(err, cap, "Install failed");
    if (!sd_probe()) sd_markLost();
    return false;
  }
  verWrite(a.file, a.ver);
  return true;
}

// ---------------------------------------------------------------------
//  Actions
// ---------------------------------------------------------------------
static uint8_t countUpdates() {
  uint8_t u = 0;
  for (uint8_t i = 0; i < s_n; i++) if (s_apps[i].status == AS_UPDATE) u++;
  return u;
}

static void doInstall(uint8_t idx) {
  if (idx >= s_n) return;
  // If a background manifest refresh is finishing on Core 0, wait briefly so two TLS sockets never overlap
  const uint32_t w0 = millis();
  while ((s_bgState == BG_RUNNING || map_busy()) && (uint32_t)(millis() - w0) < 8000) {
    busy_pump(false);
    delay(10);
  }
  map_bgTick(millis());
  if (s_bgState == BG_RUNNING || map_busy()) { ui_toast("Store busy, retry", Theme::WARN, 1800); return; }
  const StoreApp a = s_apps[idx];                        // copy: the list does not change while we block
  char err[44];
  const bool ok = downloadApp(a, err, sizeof(err));
  clearBusy();
  if (ok) {
    char msg[40];
    snprintf(msg, sizeof(msg), "Version %s", a.ver);
    loader_forgetCache(nullptr);                        // the SD file changed: ota_1 may hold the old build
    launcher_appsChanged();
    notify_push(a.name, a.status == AS_UPDATE ? "Updated" : "Installed", NL_OK);
    (void)msg;
  } else {
    ui_toast(err, strcmp(err, "Cancelled") == 0 ? Theme::WARN : Theme::ERR, 3500);
  }
  refreshStatuses();
}

static void doUninstall() {
  char path[56];
  if (!appPath(path, sizeof(path), s_target, false)) { ui_toast("Name too long", Theme::ERR); return; }
  if (SD.remove(path)) {
    verClear(s_target);
    char rid[48]; snprintf(rid, sizeof(rid), "%s:%s", isBappFile(s_target) ? "bapp" : "bin", s_target);
    dock_removeId(rid);
    launcher_appsChanged();
    ui_toast("App uninstalled", Theme::OK);
  } else if (!sd_probe()) {
    sd_markLost();
    ui_toast("SD card lost", Theme::ERR);
  } else {
    ui_toast("Uninstall failed", Theme::ERR);
  }
  refreshStatuses();
}

static void fixScroll() {
  if (s_n == 0) { s_sel = 0; s_top = 0; return; }
  if (s_sel < 0) s_sel = 0;
  if (s_sel >= s_n) s_sel = (int16_t)(s_n - 1);
  if (s_sel < s_top) s_top = s_sel;
  if (s_sel >= s_top + VISIBLE_ROWS) s_top = (int16_t)(s_sel - VISIBLE_ROWS + 1);
  const int16_t maxTop = s_n > VISIBLE_ROWS ? (int16_t)(s_n - VISIBLE_ROWS) : 0;
  if (s_top > maxTop) s_top = maxTop;
  if (s_top < 0) s_top = 0;
}

// ---------------------------------------------------------------------
//  Public API
// ---------------------------------------------------------------------
void store_init() {
  s_n = 0;
  s_fetched = false;
  s_fetchPending = false;
  s_err[0] = '\0';
  s_busyKind = 0;
  s_bgState = BG_IDLE;
  s_bgUserReq = false;
  s_wifiUpAt = 0;
  s_prefetched = false;
  s_conf.active = false;
  ui_menuClear(s_menu);
  loadCachedManifest();                                 // instant startup list from /apps/_store.json
}

void store_enter() {
  s_conf.active = false;
  s_ck = CK_NONE;
  ui_menuClear(s_menu);
  if (s_n == 0) loadCachedManifest();                   // instant display if SD mounted later
  refreshStatuses();
  fixScroll();
  const bool stale = !s_fetched || (uint32_t)(millis() - s_fetchedAt) > APP_STORE_REFRESH_MS;
  s_fetchPending = stale && wifi_connected() && sd_ready();
}

bool store_bgTick(uint32_t now, bool allowPrefetch) {
  // 1) Process finished Core 0 background manifest fetch on Core 1 (100% thread-safe SD/UI)
  if (s_bgState == BG_OK) {
    s_bgState = BG_IDLE;
    char* mbuf = s_bgBuf;
    s_bgBuf = nullptr;
    size_t mlen = s_bgLen;
    if (mbuf && mlen >= BUF_SIZE) mlen = BUF_SIZE - 1;
    if (mbuf) mbuf[mlen] = '\0';
    const bool parsed = mbuf ? parseManifest(mbuf, mlen) : false;
    if (parsed) {
      s_err[0] = '\0';
      s_fetched = true;
      s_fetchedAt = millis();
      saveCachedManifest(reinterpret_cast<const uint8_t*>(mbuf), mlen);
      refreshStatuses();
      fixScroll();
      if (s_bgUserReq) {
        char msg[32];
        snprintf(msg, sizeof(msg), "%u app%s available", s_n, s_n == 1 ? "" : "s");
        ui_toast(msg, Theme::OK, 1800);
      }
      static uint8_t updNotified = 0;
      const uint8_t u = countUpdates();
      if (u > updNotified) {
        char msg[32];
        snprintf(msg, sizeof(msg), "%u app update%s ready", (unsigned)u, u == 1 ? "" : "s");
        notify_push("App Store", msg, NL_INFO);
      }
      updNotified = u;
    } else {
      ui_copy(s_err, sizeof(s_err), "Bad manifest format");
      if (s_bgUserReq) ui_toast(s_err, Theme::ERR, 3000);
    }
    if (mbuf) free(mbuf);
    s_bgUserReq = false;
    return true;
  }

  if (s_bgState == BG_ERR) {
    s_bgState = BG_IDLE;
    if (s_bgBuf) { free(s_bgBuf); s_bgBuf = nullptr; }
    ui_copy(s_err, sizeof(s_err), s_bgErr);
    if (s_bgUserReq) ui_toast(s_err, Theme::ERR, 3000);
    s_bgUserReq = false;
    return true;
  }

  // 2) Auto pre-fetch once 2.5 s after Wi-Fi connects so App Store opens already fresh!
  if (wifi_connected()) {
    if (s_wifiUpAt == 0) s_wifiUpAt = now ? now : 1;
    if (allowPrefetch && !s_prefetched && !s_fetched && s_bgState == BG_IDLE &&
        sd_ready() && (uint32_t)(now - s_wifiUpAt) >= 2500UL) {
      s_prefetched = startBgFetch(false);
    }
  } else {
    s_wifiUpAt = 0;
  }
  return false;
}

bool store_tick(uint32_t now) {
  if (s_fetchPending) {
    s_fetchPending = false;
    if (wifi_connected()) {
      startBgFetch(s_n == 0);                           // non-blocking! never stalls UI or Web Mirror
      return true;
    }
  }
  if (s_bgState == BG_RUNNING && (uint32_t)(now - s_bgAnimAt) >= 450) {
    s_bgAnimAt = now;
    return true;                                        // subtle header "Syncing..." animation
  }
  return false;
}

static void openMenu() {
  ui_menuClear(s_menu);
  if (s_n > 0 && s_sel < s_n) {
    const StoreApp& a = s_apps[s_sel];
    ui_menuAdd(s_menu, SM_INSTALL, a.status == AS_INSTALL ? "Get" : a.status == AS_UPDATE ? "Update" : "Reinstall");
    if (a.status != AS_INSTALL) ui_menuAdd(s_menu, SM_UNINSTALL, "Uninstall");
  }
  ui_menuAdd(s_menu, SM_REFRESH, "Refresh list");
  ui_menuOpen(s_menu);
}

static void openUninstallConfirm() {
  if (s_n == 0 || s_sel >= s_n) return;
  const StoreApp& a = s_apps[s_sel];
  ui_copy(s_target, sizeof(s_target), a.file);
  ui_confirmOpen(s_conf, "Uninstall?", a.name, "Deletes the .bin from the SD card", "UNINSTALL", "CANCEL", true);
  s_ck = CK_UNINSTALL1;
}

bool store_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  (void)lp;
  (void)now;

  // --- uninstall confirmation (two steps) ---
  if (s_conf.active) {
    const uint8_t r = ui_confirmHandle(s_conf, jp);
    if (r == 1) {
      if (s_ck == CK_UNINSTALL1) {
        ui_confirmOpen(s_conf, "Are you sure?", "This cannot be undone.", s_target, "YES, DELETE", "KEEP APP", true);
        s_ck = CK_UNINSTALL2;
      } else {
        s_ck = CK_NONE;
        doUninstall();
      }
    } else if (r == 2) {
      s_ck = CK_NONE;
    }
    return jp != 0;
  }

  // --- popup menu ---
  if (s_menu.active) {
    const int8_t r = ui_menuHandle(s_menu, jp);
    if (r == -3) { sys_lock(); return true; }
    if (r == -2) return jp != 0;
    if (r == SM_INSTALL)        doInstall((uint8_t)s_sel);
    else if (r == SM_UNINSTALL) openUninstallConfirm();
    else if (r == SM_REFRESH)   { if (wifi_connected()) startBgFetch(true); else ui_toast("Wi-Fi not connected", Theme::WARN); }
    return true;
  }

  // --- prerequisites ---
  if (!sd_ready()) {
    if (jp & (KEY_ACTION | KEY_SELECT)) {
      const bool ok = sd_mount();
      ui_toast(ok ? "SD card mounted" : "No SD card found", ok ? Theme::OK : Theme::ERR);
      if (ok) store_enter();
    }
    if (jp & KEY_BACK) nav.target = NAV_HOME;
    return jp != 0;
  }
  if (!wifi_connected() && s_n == 0) {
    if (jp & (KEY_ACTION | KEY_SELECT)) nav.target = NAV_WIFI;
    if (jp & KEY_BACK) nav.target = NAV_HOME;
    return jp != 0;
  }

  // --- list ---
  bool dirty = false;
  const int16_t old = s_sel;
  if (s_n > 0) {
    if (jpr & KEY_DOWN) {
      if (s_sel < (int16_t)s_n - 1) s_sel++;
      else if (jp & KEY_DOWN) s_sel = 0;                // wrap only on a fresh press
    }
    if (jpr & KEY_UP) {
      if (s_sel > 0) s_sel--;
      else if (jp & KEY_UP) s_sel = (int16_t)s_n - 1;
    }
    fixScroll();
    if (s_sel != old) dirty = true;
  }

  if (jp & (KEY_SELECT | KEY_ACTION)) {
    if (s_n == 0) {
      startBgFetch(true);                                        // empty list or an earlier error: try again
    } else {
      const StoreApp& a = s_apps[s_sel];
      if (a.status == AS_INSTALLED) {
        if (appPath(nav.path, sizeof(nav.path), a.file, false)) {
          nav.force = false;
          nav.target = isBappFile(a.file) ? NAV_RUN_BAPP : NAV_LAUNCH_APP;
        }
      } else if (!wifi_connected()) {
        ui_toast("Offline: connect Wi-Fi", Theme::WARN, 1800);
      } else {
        doInstall((uint8_t)s_sel);
      }
    }
    dirty = true;
  }
  if (jp & KEY_MENU) {
    openMenu();
    dirty = true;
  }
  if (jp & KEY_BACK) {
    nav.target = NAV_HOME;
    dirty = true;
  }
  return dirty;
}

// ---------------------------------------------------------------------
//  Drawing
// ---------------------------------------------------------------------
static void drawRow(StripCanvas& c, const StoreApp& a, int16_t y, bool sel) {
  if (!c.intersects(y, ROW_H)) return;
  ui_card(c, 6, y + 1, 224, ROW_H - 3, sel);

  const int16_t ty = y + 12;
  char buf[16];
  const char l0 = a.name[0];
  ui_appIcon(c, ui_iconForAppId(a.file), 11, y + 3, 24, l0, ui_iconColor(ui_iconForAppId(a.file), a.file));       // coloured squircle with the app initial

  char nm[20];
  ui_fitLabel(a.name, nm, sizeof(nm), 58, false);
  ui_label(c, 40, (int16_t)(y + 8), Theme::TEXT, nm);

  ui_fitText(a.ver, buf, sizeof(buf), 5);
  ui_text(c, 92, ty, 1, Theme::TEXT_DIM, buf);

  fmtSize(a.size, buf, sizeof(buf));
  ui_textRight(c, 176, ty, 1, Theme::TEXT_DIM, buf);

  const char* label;
  uint16_t fill;
  switch (a.status) {
    case AS_UPDATE:    label = "UPD";    fill = Theme::WARN;   break;
    case AS_INSTALLED: label = "OPEN";   fill = Theme::OK;     break;
    default:           label = "GET";    fill = Theme::ACCENT; break;
  }
  ui_pill(c, 180, y + 8, 44, 16, label, wifi_connected() || a.status == AS_INSTALLED ? fill : Theme::BORDER, 0xFFFF);
}

void store_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);

  if (s_busyKind != 0) {                                 // fetching / downloading
    ui_progressDraw(c, s_busyTitle, s_busyMsg, (int8_t)(s_busyPct < 0 ? -1 : s_busyPct));
    ui_softkeys(c, "", "", "CANCEL");
    return;
  }

  ui_statusBar(c, nullptr);

  if (s_conf.active) {
    ui_confirmDraw(c, s_conf);
    ui_softkeys(c, "", "OK", "CANCEL");
    return;
  }

  if (!sd_ready()) {
    ui_textCentered(c, TFT_W / 2, 92, 2, Theme::WARN, "No SD card");
    ui_textCentered(c, TFT_W / 2, 122, 1, Theme::TEXT_DIM, "Apps are stored on the SD card.");
    ui_textCentered(c, TFT_W / 2, 136, 1, Theme::TEXT_DIM, "Insert one and press RETRY.");
    ui_softkeys(c, "", "RETRY", "BACK");
    return;
  }
  if (!wifi_connected() && s_n == 0) {
    ui_header(c, "App Store", "Offline");
    ui_labelCentered(c, TFT_W / 2, 92, Theme::WARN, "Not online", true);
    ui_textCentered(c, TFT_W / 2, 122, 1, Theme::TEXT_DIM, "Connect Wi-Fi to browse apps.");
    ui_softkeys(c, "", "Wi-Fi", "Back");
    return;
  }

  // Header strip
  ui_header(c, "App Store", wifi_connected() ? (s_bgState == BG_RUNNING ? "Syncing.." : "Online") : "Cached");
  if (false) {
    c.fillRoundRect(6, 22, 228, 17, 8, Theme::SURFACE);
    char buf[40];
    if (s_bgState == BG_RUNNING && s_n == 0) {
      snprintf(buf, sizeof(buf), "Updating list%.*s", (int)((millis() / 450) % 4), "...");
      ui_text(c, 14, 26, 1, Theme::ACCENT, buf);
    } else if (s_err[0] && s_n == 0) {
      ui_fitText(s_err, buf, sizeof(buf), 34);
      ui_text(c, 14, 26, 1, Theme::ERR, buf);
    } else {
      snprintf(buf, sizeof(buf), "%u app%s", (unsigned)s_n, s_n == 1 ? "" : "s");
      ui_text(c, 14, 26, 1, Theme::TEXT, buf);
      if (s_bgState == BG_RUNNING) {
        ui_textRight(c, 226, 26, 1, Theme::ACCENT, "Syncing...");
      } else {
        const uint8_t up = countUpdates();
        if (up) {
          char u[20];
          snprintf(u, sizeof(u), "%u update%s", (unsigned)up, up == 1 ? "" : "s");
          ui_textRight(c, 226, 26, 1, Theme::WARN, u);
        }
      }
    }
  }

  if (s_n == 0) {
    ui_textCentered(c, TFT_W / 2, 110, 1, Theme::TEXT_DIM, s_bgState == BG_RUNNING ? "Loading apps in background..." : (s_err[0] ? "Press RETRY to try again" : "No apps in the manifest"));
  } else {
    for (uint8_t i = 0; i < VISIBLE_ROWS; i++) {
      const int16_t idx = s_top + i;
      if (idx >= s_n) break;
      drawRow(c, s_apps[idx], LIST_Y + i * ROW_H, idx == s_sel);
    }
    ui_scrollbar(c, 234, LIST_Y, VISIBLE_ROWS * ROW_H, s_n, VISIBLE_ROWS, s_top);
  }

  const char* center = "RETRY";
  if (s_n > 0 && s_sel < s_n) {
    const uint8_t st = s_apps[s_sel].status;
    center = (st == AS_INSTALLED) ? "OPEN" : (st == AS_UPDATE ? "UPDATE" : "GET");
  }
  ui_softkeys(c, "MENU", center, "BACK");
  if (s_menu.active) ui_menuDraw(c, s_menu);
}
