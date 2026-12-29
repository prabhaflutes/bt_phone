#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <SD.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <esp32/rom/tjpgd.h>
#include "app_map.h"
#include "sd_storage.h"
#include "wifi_manager.h"
#include "gps_nmea.h"
#include "gps_logger.h"
#include "keypad_165.h"
#include "sys_ctrl.h"
#include "app_store.h"
#include "shared_state.h"

// ---------------------------------------------------------------------
//  Constants & Modes
// ---------------------------------------------------------------------
static constexpr int16_t  MAP_CX        = TFT_W / 2;            // 120
static constexpr int16_t  MAP_CY        = TFT_H / 2;            // 120
static constexpr int32_t  TILE_SZ       = 256;
static constexpr uint32_t TILE_BYTES    = 256UL * 256UL * 2UL;  // 131072 bytes (.565)
static constexpr uint32_t MAX_JPG_RAM   = 56000UL;              // 56 KB cap for RAM JPEG buffer
static constexpr uint32_t MIN_TLS_BLK   = 36UL * 1024UL;

enum MapStyle : uint8_t { MS_STREET = 0, MS_SAT, MS_TOPO, MS_COUNT };
enum MapView  : uint8_t { MV_MAP = 0, MV_SEARCH_IN, MV_SEARCH_RES, MV_TIMELINE };
enum MapMenuId : uint8_t {
  MM_SEARCH = 1,
  MM_SAVE_20KM,
  MM_TIMELINE,
  MM_TRACK,
  MM_RECENTER,
  MM_STYLE,
  MM_AUTO20,
  MM_GPS_STATUS,
  MM_GPS_SETTINGS
};

static const char* const STYLE_NAME[MS_COUNT] = {"Street", "Satellite", "Topo"};
static const char* const STYLE_CODE[MS_COUNT] = {"s", "i", "t"};
static const char* const STYLE_SVC[MS_COUNT]  = {
    "World_Street_Map",
    "World_Imagery",
    "World_Topo_Map"
};

// ---------------------------------------------------------------------
//  Map viewport & UI state
// ---------------------------------------------------------------------
static MapView  s_view = MV_MAP;
static double   s_lat = MAP_DEFAULT_LAT;
static double   s_lon = MAP_DEFAULT_LON;
static uint8_t  s_zoom = 14;
static uint8_t  s_style = MS_STREET;
static bool     s_followGps = false;
static bool     s_inited = false;
static bool     s_saveDue = false;
static uint32_t s_saveAt = 0;
static uint32_t s_lastInputAt = 0;
static uint32_t s_lastGpsSeq = 0;
static int32_t  s_lastFixLat = 0, s_lastFixLon = 0;
static uint32_t s_lastFixAt = 0;
static bool     s_auto20Done = false;
static bool     s_auto20On = true;    // auto 20 km download; switch in the map MENU

static UiMenu   s_menu;
static char     s_status[28] = "";

// Destination pin from Place Search
static bool     s_pinValid = false;
static double   s_pinLat = 0.0, s_pinLon = 0.0;
static char     s_pinName[24] = "";

// 4-slot open tile handles + bulk 16-row strip read buffer (allocated ONLY while Map is open!)
struct OpenTile {
  bool    used;
  bool    exists;
  int32_t tx, ty;
  uint8_t z, style;
  File    f;
};
static OpenTile  s_vis[4];
static uint16_t* s_stripTile = nullptr;   // 256 * STRIP_H * 2 = 8192 bytes

// Failed-tile cooldown
struct FailTile { int32_t tx, ty; uint8_t z, style; uint32_t at; };
static FailTile s_fails[12];
static uint8_t  s_failNext = 0;

// ---------------------------------------------------------------------
//  Compact 20 km x 20 km Multi-Zoom Offline Area Queue (zero big arrays!)
// ---------------------------------------------------------------------
struct ZoomBox { uint8_t z; int32_t x0, x1, y0, y1; };
static constexpr uint8_t AREA_LEVELS = 5; // Z11, Z12, Z13, Z14 (20km), Z15 (center 4km)
static ZoomBox  s_area[AREA_LEVELS];
static bool     s_areaActive = false;
static uint8_t  s_areaStyle = MS_STREET;
static uint8_t  s_areaLvl = 0;
static int32_t  s_areaCurX = 0, s_areaCurY = 0;
static uint16_t s_areaTotal = 0;
static uint16_t s_areaDone = 0;
static uint16_t s_areaFailed = 0;

// ---------------------------------------------------------------------
//  Live GPS Breadcrumb & Loaded Daily Timeline Route (120 points = 960 B)
// ---------------------------------------------------------------------
struct TrailPt { int32_t latE7, lonE7; };
static constexpr uint8_t TRAIL_MAX = 120;
static TrailPt  s_trail[TRAIL_MAX];
static uint8_t  s_trailN = 0;
static char     s_timelineLabel[24] = "";

// Timeline day picker list (/tracks/*.csv)
static constexpr uint8_t TL_MAX_FILES = 16;
static char     s_tlFiles[TL_MAX_FILES][24];
static uint8_t  s_tlCount = 0;
static uint8_t  s_tlSel = 0, s_tlTop = 0;

// ---------------------------------------------------------------------
//  Place Search (Nominatim T9 + up to 5 results)
// ---------------------------------------------------------------------
struct SearchHit { char name[36]; double lat; double lon; };
static T9Engine  s_t9;
static char      s_query[36] = "";
static SearchHit s_hits[5];
static uint8_t   s_hitCount = 0;
static uint8_t   s_hitSel = 0;
static bool      s_searching = false;
static char      s_searchErr[36] = "";

// ---------------------------------------------------------------------
//  Core 0 Non-Blocking Network Worker (ZERO SD SPI access on Core 0!)
// ---------------------------------------------------------------------
enum BgJob  : uint8_t { MJOB_NONE = 0, MJOB_TILE = 1, MJOB_SEARCH = 2 };
enum BgStat : uint8_t { MBG_IDLE = 0, MBG_RUN = 1, MBG_TILE_OK = 2, MBG_TILE_ERR = 3, MBG_SEARCH_OK = 4, MBG_SEARCH_ERR = 5 };

static volatile uint8_t s_bgState = MBG_IDLE;
static uint8_t          s_bgJob = MJOB_NONE;
static uint8_t          s_bgStyle = 0, s_bgZ = 0;
static int32_t          s_bgTx = 0, s_bgTy = 0;
static bool             s_bgIsArea = false;
static char             s_bgUrl[192] = "";
static uint8_t*         s_bgJpg = nullptr;
static size_t           s_bgJpgLen = 0;
static char*            s_bgSearchBuf = nullptr;
static size_t           s_bgSearchLen = 0;

// ---------------------------------------------------------------------
//  Web Mercator helpers
// ---------------------------------------------------------------------
static double clampLat(double lat) { return lat > 85.051128 ? 85.051128 : (lat < -85.051128 ? -85.051128 : lat); }
static double wrapLon(double lon)  { while (lon >= 180.0) lon -= 360.0; while (lon < -180.0) lon += 360.0; return lon; }
static int32_t tilesAt(uint8_t z)  { return 1L << z; }

static void latLonToWorldPx(double lat, double lon, uint8_t z, double& wx, double& wy) {
  lat = clampLat(lat); lon = wrapLon(lon);
  const double scale = (double)TILE_SZ * (double)tilesAt(z);
  wx = (lon + 180.0) / 360.0 * scale;
  const double rad = lat * (M_PI / 180.0);
  wy = (1.0 - log(tan(rad) + 1.0 / cos(rad)) / M_PI) * 0.5 * scale;
}

static void worldPxToLatLon(double wx, double wy, uint8_t z, double& lat, double& lon) {
  const double scale = (double)TILE_SZ * (double)tilesAt(z);
  while (wx < 0.0) wx += scale; while (wx >= scale) wx -= scale;
  if (wy < 0.0) wy = 0.0; if (wy > scale - 1.0) wy = scale - 1.0;
  lon = wx / scale * 360.0 - 180.0;
  const double n = M_PI - 2.0 * M_PI * wy / scale;
  lat = clampLat((180.0 / M_PI) * atan(sinh(n)));
}

static int32_t wrapTileX(int32_t tx, uint8_t z) { const int32_t n = tilesAt(z); tx %= n; return tx < 0 ? tx + n : tx; }

// ---------------------------------------------------------------------
//  Preferences & SD paths
// ---------------------------------------------------------------------
static void savePrefsNow() {
  Preferences p;
  if (p.begin("baseos", false)) {
    p.putDouble("m_lat", s_lat);
    p.putDouble("m_lon", s_lon);
    p.putUChar("m_z", s_zoom);
    p.putUChar("m_st", s_style);
    p.putBool("m_auto20", s_auto20On);
    p.end();
  }
  s_saveDue = false;
}
static void scheduleSave() { s_saveDue = true; s_saveAt = millis() + 1500; }

static void tilePath(char* out, size_t cap, uint8_t style, uint8_t z, int32_t tx, int32_t ty) {
  snprintf(out, cap, MAP_CACHE_DIR "/%s/%u/%ld/%ld.565",
           STYLE_CODE[style < MS_COUNT ? style : 0], (unsigned)z, (long)tx, (long)ty);
}

static void ensureTileDirs(uint8_t style, uint8_t z, int32_t tx) {
  char d[48];
  if (!SD.exists(MAP_CACHE_DIR)) SD.mkdir(MAP_CACHE_DIR);
  snprintf(d, sizeof(d), MAP_CACHE_DIR "/%s", STYLE_CODE[style < MS_COUNT ? style : 0]);
  if (!SD.exists(d)) SD.mkdir(d);
  snprintf(d, sizeof(d), MAP_CACHE_DIR "/%s/%u", STYLE_CODE[style < MS_COUNT ? style : 0], (unsigned)z);
  if (!SD.exists(d)) SD.mkdir(d);
  snprintf(d, sizeof(d), MAP_CACHE_DIR "/%s/%u/%ld", STYLE_CODE[style < MS_COUNT ? style : 0], (unsigned)z, (long)tx);
  if (!SD.exists(d)) SD.mkdir(d);
}

// ---------------------------------------------------------------------
//  Visible 2x2 open tile cache
// ---------------------------------------------------------------------
static void closeVisibleTiles() {
  for (uint8_t i = 0; i < 4; i++) {
    if (s_vis[i].f) s_vis[i].f.close();
    s_vis[i].used = false;
    s_vis[i].exists = false;
  }
}

static void syncVisibleTiles() {
  double wx, wy;
  latLonToWorldPx(s_lat, s_lon, s_zoom, wx, wy);
  const int32_t leftPx = (int32_t)floor(wx) - MAP_CX;
  const int32_t topPx  = (int32_t)floor(wy) - MAP_CY;
  const int32_t tx0 = (int32_t)floor((double)leftPx / (double)TILE_SZ);
  const int32_t ty0 = (int32_t)floor((double)topPx  / (double)TILE_SZ);
  const int32_t maxT = tilesAt(s_zoom);

  int32_t wantX[4], wantY[4];
  bool wantValid[4];
  for (uint8_t i = 0; i < 4; i++) {
    wantX[i] = wrapTileX(tx0 + (i & 1), s_zoom);
    wantY[i] = ty0 + ((i >> 1) & 1);
    wantValid[i] = (wantY[i] >= 0 && wantY[i] < maxT);
  }

  for (uint8_t i = 0; i < 4; i++) {
    if (!s_vis[i].used) continue;
    bool keep = false;
    for (uint8_t j = 0; j < 4; j++) {
      if (wantValid[j] && s_vis[i].tx == wantX[j] && s_vis[i].ty == wantY[j] &&
          s_vis[i].z == s_zoom && s_vis[i].style == s_style) { keep = true; break; }
    }
    if (!keep) { if (s_vis[i].f) s_vis[i].f.close(); s_vis[i].used = false; s_vis[i].exists = false; }
  }

  for (uint8_t j = 0; j < 4; j++) {
    if (!wantValid[j]) continue;
    bool found = false;
    for (uint8_t i = 0; i < 4; i++) {
      if (s_vis[i].used && s_vis[i].tx == wantX[j] && s_vis[i].ty == wantY[j] &&
          s_vis[i].z == s_zoom && s_vis[i].style == s_style) { found = true; break; }
    }
    if (found) continue;
    for (uint8_t i = 0; i < 4; i++) {
      if (s_vis[i].used) continue;
      s_vis[i].used = true; s_vis[i].tx = wantX[j]; s_vis[i].ty = wantY[j];
      s_vis[i].z = s_zoom; s_vis[i].style = s_style; s_vis[i].exists = false;
      if (sd_ready()) {
        char p[56]; tilePath(p, sizeof(p), s_style, s_zoom, wantX[j], wantY[j]);
        File f = SD.open(p, FILE_READ);
        if (f && !f.isDirectory() && f.size() == TILE_BYTES) { s_vis[i].f = f; s_vis[i].exists = true; }
        else if (f) f.close();
      }
      break;
    }
  }
}

static OpenTile* findOpenTile(int32_t tx, int32_t ty) {
  for (uint8_t i = 0; i < 4; i++) {
    if (s_vis[i].used && s_vis[i].exists && s_vis[i].tx == tx && s_vis[i].ty == ty &&
        s_vis[i].z == s_zoom && s_vis[i].style == s_style) return &s_vis[i];
  }
  return nullptr;
}

static bool isFailedRecent(uint8_t style, uint8_t z, int32_t tx, int32_t ty, uint32_t now) {
  for (uint8_t i = 0; i < 12; i++) {
    if (s_fails[i].at != 0 && s_fails[i].tx == tx && s_fails[i].ty == ty && s_fails[i].z == z && s_fails[i].style == style) {
      if ((uint32_t)(now - s_fails[i].at) < 12000UL) return true;
      s_fails[i].at = 0;
    }
  }
  return false;
}
static void markFailed(uint8_t style, uint8_t z, int32_t tx, int32_t ty, uint32_t now) {
  s_fails[s_failNext] = {tx, ty, z, style, now ? now : 1};
  s_failNext = (uint8_t)((s_failNext + 1) % 12);
}
static void clearFailed() { memset(s_fails, 0, sizeof(s_fails)); }

// ---------------------------------------------------------------------
//  Fast RAM-to-SD ESP32 ROM TJpgDec (runs on Core 1 in ~30 ms!)
// ---------------------------------------------------------------------
struct RamJpgCtx {
  const uint8_t* data;
  size_t         len;
  size_t         pos;
  File*          outFile;
  uint16_t*      band;       // 256 * 16 RGB565 (8192 bytes)
  uint16_t       bandY0;
  bool           writeErr;
};

static UINT ramJpgIn(JDEC* jd, BYTE* buf, UINT len) {
  RamJpgCtx* c = reinterpret_cast<RamJpgCtx*>(jd->device);
  if (!c || c->pos >= c->len) return 0;
  size_t avail = c->len - c->pos;
  if (len > avail) len = (UINT)avail;
  if (buf) memcpy(buf, c->data + c->pos, len);
  c->pos += len;
  return len;
}

static bool flushBand(RamJpgCtx* c, uint16_t rows) {
  if (rows == 0) return true;
  const size_t bytes = (size_t)rows * TILE_SZ * 2;
  const size_t w = c->outFile->write(reinterpret_cast<const uint8_t*>(c->band), bytes);
  delay(1);
  if (w != bytes) { c->writeErr = true; return false; }
  return true;
}

static UINT ramJpgOut(JDEC* jd, void* bitmap, JRECT* rect) {
  RamJpgCtx* c = reinterpret_cast<RamJpgCtx*>(jd->device);
  if (!c || c->writeErr) return 0;
  while (rect->top >= (WORD)(c->bandY0 + 16)) {
    if (!flushBand(c, 16)) return 0;
    c->bandY0 = (uint16_t)(c->bandY0 + 16);
    memset(c->band, 0, TILE_SZ * 16 * 2);
  }
  const uint8_t* src = reinterpret_cast<const uint8_t*>(bitmap);
  for (uint16_t y = rect->top; y <= rect->bottom; y++) {
    if (y >= TILE_SZ) { src += (size_t)(rect->right - rect->left + 1) * 3; continue; }
    while (y >= (uint16_t)(c->bandY0 + 16)) {
      if (!flushBand(c, 16)) return 0;
      c->bandY0 = (uint16_t)(c->bandY0 + 16);
      memset(c->band, 0, TILE_SZ * 16 * 2);
    }
    uint16_t* dst = c->band + (size_t)(y - c->bandY0) * TILE_SZ + rect->left;
    for (uint16_t x = rect->left; x <= rect->right; x++) {
      const uint8_t r = src[0], g = src[1], b = src[2];
      src += 3;
      if (x < TILE_SZ) *dst++ = rgb565(r, g, b);
    }
  }
  return 1;
}

static bool decodeRamJpgToSd(const uint8_t* jpg, size_t jpgLen, uint8_t style, uint8_t z, int32_t tx, int32_t ty) {
  if (!sd_ready() || !jpg || jpgLen < 128) return false;
  closeVisibleTiles();
  ensureTileDirs(style, z, tx);
  const char* tmpPath = MAP_CACHE_DIR "/_tmp.565";
  SD.remove(tmpPath);
  File fout = SD.open(tmpPath, FILE_WRITE);
  if (!fout) return false;

  void* work = malloc(4096);
  uint16_t* band = s_stripTile ? s_stripTile : reinterpret_cast<uint16_t*>(malloc(TILE_SZ * 16 * 2));
  const bool ownBand = (band != s_stripTile);
  if (!work || !band) {
    if (work) free(work);
    if (ownBand && band) free(band);
    fout.close(); SD.remove(tmpPath);
    return false;
  }
  memset(band, 0, TILE_SZ * 16 * 2);

  JDEC jdec;
  RamJpgCtx ctx = {jpg, jpgLen, 0, &fout, band, 0, false};
  bool ok = false;
  JRESULT res = jd_prepare(&jdec, ramJpgIn, work, 4096, &ctx);
  if (res == JDR_OK && jdec.width == TILE_SZ && jdec.height == TILE_SZ) {
    res = jd_decomp(&jdec, ramJpgOut, 0);
    if (res == JDR_OK && !ctx.writeErr) {
      const uint16_t rem = (ctx.bandY0 < TILE_SZ) ? (uint16_t)(TILE_SZ - ctx.bandY0) : 0;
      ok = flushBand(&ctx, rem);
    }
  }
  free(work);
  if (ownBand) free(band);
  fout.close();

  if (ok) {
    char dst[56]; tilePath(dst, sizeof(dst), style, z, tx, ty);
    SD.remove(dst);
    ok = SD.rename(tmpPath, dst);
  }
  if (!ok) SD.remove(tmpPath);
  return ok;
}

// ---------------------------------------------------------------------
//  Core 0 Async Worker Task (downloads tile JPEG or Nominatim JSON into RAM)
// ---------------------------------------------------------------------
static void mapBgTask(void* arg) {
  (void)arg;
  const uint8_t job = s_bgJob;
  bool ok = false;

  if (WiFi.status() == WL_CONNECTED && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= MIN_TLS_BLK) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setConnectTimeout(MAP_HTTP_TIMEOUT_MS);
    http.setTimeout(MAP_HTTP_TIMEOUT_MS);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (job == MJOB_SEARCH) http.setUserAgent("BaseOS-Handheld/3.1 (ESP32)");

    if (http.begin(client, s_bgUrl)) {
      const int code = http.GET();
      if (code == 200) {
        WiFiClient* st = http.getStreamPtr();
        if (job == MJOB_TILE) {
          const int total = http.getSize();
          const size_t cap = (total > 0 && (uint32_t)total <= MAX_JPG_RAM) ? (size_t)total : 40960;
          if (total <= 0 || (uint32_t)total <= MAX_JPG_RAM) {
            uint8_t* buf = reinterpret_cast<uint8_t*>(malloc(cap));
            if (buf) {
              size_t got = 0;
              uint32_t last = millis();
              bool err = false;
              while ((http.connected() || st->available() > 0) && (total < 0 || got < (size_t)total)) {
                const size_t av = st->available();
                if (av > 0) {
                  size_t want = cap - got;
                  if (want == 0) { err = true; break; }
                  if (want > av) want = av;
                  if (want > 1024) want = 1024;
                  const int r = st->readBytes(buf + got, want);
                  if (r > 0) { got += (size_t)r; last = millis(); }
                } else {
                  if (!http.connected() || (uint32_t)(millis() - last) > MAP_HTTP_TIMEOUT_MS) { if (total > 0 && got < (size_t)total) err = true; break; }
                  vTaskDelay(pdMS_TO_TICKS(4));
                }
              }
              if (!err && got >= 256) { s_bgJpg = buf; s_bgJpgLen = got; ok = true; }
              else free(buf);
            }
          }
        } else if (job == MJOB_SEARCH) {
          static constexpr size_t SCAP = 4096;
          char* buf = reinterpret_cast<char*>(malloc(SCAP));
          if (buf) {
            size_t got = 0;
            uint32_t last = millis();
            while ((http.connected() || st->available() > 0) && got < SCAP - 1) {
              const size_t av = st->available();
              if (av > 0) {
                size_t want = (SCAP - 1) - got;
                if (want > av) want = av;
                if (want > 512) want = 512;
                const int r = st->readBytes(reinterpret_cast<uint8_t*>(buf + got), want);
                if (r > 0) { got += (size_t)r; last = millis(); }
              } else {
                if (!http.connected() || (uint32_t)(millis() - last) > 2500) break;
                vTaskDelay(pdMS_TO_TICKS(5));
              }
            }
            buf[got] = '\0';
            if (got > 2) { s_bgSearchBuf = buf; s_bgSearchLen = got; ok = true; }
            else free(buf);
          }
        }
      }
      http.end();
    }
  }

  if (job == MJOB_TILE) s_bgState = ok ? MBG_TILE_OK : MBG_TILE_ERR;
  else                  s_bgState = ok ? MBG_SEARCH_OK : MBG_SEARCH_ERR;
  vTaskDelete(nullptr);
}

static bool launchBgTile(uint8_t style, uint8_t z, int32_t tx, int32_t ty, bool isArea) {
  if (s_bgState != MBG_IDLE || store_bgBusy() || !wifi_connected()) return false;
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < MIN_TLS_BLK) return false;
  s_bgJob = MJOB_TILE; s_bgStyle = style; s_bgZ = z; s_bgTx = tx; s_bgTy = ty; s_bgIsArea = isArea;
  s_bgJpg = nullptr; s_bgJpgLen = 0;
  snprintf(s_bgUrl, sizeof(s_bgUrl),
           "https://server.arcgisonline.com/ArcGIS/rest/services/%s/MapServer/tile/%u/%ld/%ld",
           STYLE_SVC[style < MS_COUNT ? style : 0], (unsigned)z, (long)ty, (long)tx);
  s_bgState = MBG_RUN;
  if (xTaskCreatePinnedToCore(mapBgTask, "map_bg", 10240, nullptr, 1, nullptr, 0) != pdPASS) {
    s_bgState = MBG_IDLE;
    return false;
  }
  return true;
}

static bool launchBgSearch(const char* query) {
  if (s_bgState != MBG_IDLE || store_bgBusy() || !wifi_connected() || !query || !query[0]) return false;
  char enc[96]; size_t o = 0;
  for (size_t i = 0; query[i] && o + 4 < sizeof(enc); i++) {
    const unsigned char c = (unsigned char)query[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') enc[o++] = (char)c;
    else if (c == ' ') enc[o++] = '+';
    else { snprintf(enc + o, 4, "%%%02X", (unsigned)c); o += 3; }
  }
  enc[o] = '\0';
  s_bgJob = MJOB_SEARCH; s_bgSearchBuf = nullptr; s_bgSearchLen = 0;
  snprintf(s_bgUrl, sizeof(s_bgUrl),
           "https://nominatim.openstreetmap.org/search?q=%s&format=json&limit=5", enc);
  s_bgState = MBG_RUN;
  if (xTaskCreatePinnedToCore(mapBgTask, "map_srch", 10240, nullptr, 1, nullptr, 0) != pdPASS) {
    s_bgState = MBG_IDLE;
    return false;
  }
  return true;
}

// Parse Nominatim JSON array: [{"lat":"25.59","lon":"85.13","display_name":"Patna, Bihar..."}, ...]
static void parseNominatim(const char* buf, size_t len) {
  s_hitCount = 0; s_hitSel = 0;
  const char* p = buf; const char* e = buf + len;
  while (p < e && s_hitCount < 5) {
    const char* latK = strstr(p, "\"lat\":\"");
    if (!latK || latK >= e) break;
    const char* lonK = strstr(latK + 7, "\"lon\":\"");
    const char* namK = strstr(latK + 7, "\"display_name\":\"");
    if (!lonK || !namK || lonK >= e || namK >= e) break;
    SearchHit& h = s_hits[s_hitCount];
    h.lat = strtod(latK + 7, nullptr);
    h.lon = strtod(lonK + 7, nullptr);
    const char* ns = namK + 16;
    size_t o = 0;
    while (ns < e && *ns != '"' && o + 1 < sizeof(h.name)) {
      if (*ns == '\\' && ns + 1 < e) ns++;
      h.name[o++] = *ns++;
    }
    h.name[o] = '\0';
    if (h.name[0] && fabs(h.lat) <= 85.1 && fabs(h.lon) <= 180.1) s_hitCount++;
    p = ns;
  }
}

// ---------------------------------------------------------------------
//  20 km x 20 km Multi-Zoom Offline Area Builder (Z11..Z14 + Z15 center)
// ---------------------------------------------------------------------
static void startSave20Km(double lat, double lon) {
  if (!sd_ready())       { ui_toast("No SD card", Theme::ERR, 2000); return; }
  if (!wifi_connected()) { ui_toast("Connect Wi-Fi first", Theme::WARN, 2000); return; }

  const double dLat = 10.0 / 111.12; // +-10 km = 20 km span
  const double cosL = cos(lat * (M_PI / 180.0));
  const double dLon = 10.0 / (111.12 * (cosL > 0.2 ? cosL : 0.2));

  static const uint8_t kZooms[AREA_LEVELS] = {11, 12, 13, 14, 15};
  s_areaTotal = 0;
  for (uint8_t i = 0; i < AREA_LEVELS; i++) {
    const uint8_t z = kZooms[i];
    const double span = (z == 15) ? 0.2 : 1.0; // Z11-Z14 = full 20km, Z15 = 4km center detail
    double wx0, wy0, wx1, wy1;
    latLonToWorldPx(lat + dLat * span, lon - dLon * span, z, wx0, wy0);
    latLonToWorldPx(lat - dLat * span, lon + dLon * span, z, wx1, wy1);
    const int32_t maxT = tilesAt(z) - 1;
    int32_t x0 = (int32_t)floor(wx0 / TILE_SZ), x1 = (int32_t)floor(wx1 / TILE_SZ);
    int32_t y0 = (int32_t)floor(wy0 / TILE_SZ), y1 = (int32_t)floor(wy1 / TILE_SZ);
    if (x0 < 0) x0 = 0; if (x1 > maxT) x1 = maxT; if (x1 < x0) x1 = x0;
    if (y0 < 0) y0 = 0; if (y1 > maxT) y1 = maxT; if (y1 < y0) y1 = y0;
    s_area[i] = {z, x0, x1, y0, y1};
    s_areaTotal = (uint16_t)(s_areaTotal + (uint16_t)((x1 - x0 + 1) * (y1 - y0 + 1)));
  }
  s_areaStyle = s_style;
  s_areaLvl = 0;
  s_areaCurX = s_area[0].x0;
  s_areaCurY = s_area[0].y0;
  s_areaDone = 0;
  s_areaFailed = 0;
  s_areaActive = true;
  clearFailed();
  char m[32];
  snprintf(m, sizeof(m), "20km offline: %u tiles", (unsigned)s_areaTotal);
  ui_toast(m, Theme::ACCENT, 2200);
}

static bool nextAreaTile(uint8_t& z, int32_t& tx, int32_t& ty) {
  uint8_t checks = 0;
  while (s_areaActive && s_areaLvl < AREA_LEVELS) {
    if (++checks > 6) return false;  // continue on the next loop pass
    const ZoomBox& b = s_area[s_areaLvl];
    const int32_t cx = s_areaCurX, cy = s_areaCurY;
    // Advance cursor
    if (++s_areaCurX > b.x1) {
      s_areaCurX = b.x0;
      if (++s_areaCurY > b.y1) {
        s_areaLvl++;
        if (s_areaLvl < AREA_LEVELS) { s_areaCurX = s_area[s_areaLvl].x0; s_areaCurY = s_area[s_areaLvl].y0; }
      }
    }
    s_areaDone++;
    char p[56]; tilePath(p, sizeof(p), s_areaStyle, b.z, cx, cy);
    if (SD.exists(p)) continue; // already saved -> skip instantly!
    z = b.z; tx = cx; ty = cy;
    return true;
  }
  if (s_areaActive) {
    s_areaActive = false;
    if (s_areaFailed > 0) {
      char fm[32];
      snprintf(fm, sizeof(fm), "20km done (%u failed)", (unsigned)s_areaFailed);
      ui_toast(fm, Theme::WARN, 2800);
    } else {
      ui_toast("20km offline map saved!", Theme::OK, 2500);
    }
  }
  return false;
}

// ---------------------------------------------------------------------
//  Timeline loader (/tracks/*.csv -> plots route + computes km/max speed)
// ---------------------------------------------------------------------
static void loadTimelineList() {
  s_tlCount = 0; s_tlSel = 0; s_tlTop = 0;
  if (!sd_ready()) return;
  File d = SD.open(TRACK_DIR);
  if (!d || !d.isDirectory()) { if (d) d.close(); return; }
  while (s_tlCount < TL_MAX_FILES) {
    File f = d.openNextFile();
    if (!f) break;
    if (!f.isDirectory()) {
      const char* nm = sd_baseName(f.name());
      if (nm[0] && nm[0] != '.') ui_copy(s_tlFiles[s_tlCount++], sizeof(s_tlFiles[0]), nm);
    }
    f.close();
  }
  d.close();
  // Sort newest date first (descending)
  for (uint8_t i = 1; i < s_tlCount; i++) {
    char key[24]; ui_copy(key, sizeof(key), s_tlFiles[i]);
    int j = (int)i - 1;
    while (j >= 0 && strcasecmp(s_tlFiles[j], key) < 0) { ui_copy(s_tlFiles[j + 1], sizeof(s_tlFiles[0]), s_tlFiles[j]); j--; }
    ui_copy(s_tlFiles[j + 1], sizeof(s_tlFiles[0]), key);
  }
}

static void loadTimelineRoute(const char* filename) {
  if (!sd_ready() || !filename || !filename[0]) return;
  char path[48]; snprintf(path, sizeof(path), TRACK_DIR "/%s", filename);
  File f = SD.open(path, FILE_READ);
  if (!f) { ui_toast("Cannot open track", Theme::ERR, 1800); return; }

  s_trailN = 0;
  double distM = 0.0;
  float maxSpd = 0.0f;
  bool havePrev = false;
  int32_t prevLat = 0, prevLon = 0;
  uint32_t totalPts = 0;
  char line[96];

  uint8_t k = 0;
  while (f.available()) {
    if (++k == 0) { gps_poll(); delay(1); }
    const size_t n = f.readBytesUntil('\n', line, sizeof(line) - 1);
    line[n] = '\0';
    if (n < 15 || line[0] == 't') continue; // skip header "time,lat,lon,alt,speed"
    char* c1 = strchr(line, ','); if (!c1) continue;
    char* c2 = strchr(c1 + 1, ','); if (!c2) continue;
    char* c3 = strchr(c2 + 1, ','); if (!c3) continue;
    char* c4 = strchr(c3 + 1, ',');
    const double lat = strtod(c1 + 1, nullptr);
    const double lon = strtod(c2 + 1, nullptr);
    const float  spd = c4 ? strtof(c4 + 1, nullptr) : 0.0f;
    if (fabs(lat) > 85.1 || fabs(lon) > 180.1) continue;
    if (spd > maxSpd) maxSpd = spd;

    const int32_t laE7 = (int32_t)llround(lat * 1e7);
    const int32_t loE7 = (int32_t)llround(lon * 1e7);
    if (havePrev) {
      const double dLa = (double)(laE7 - prevLat) * 0.01111949;
      const double dLo = (double)(loE7 - prevLon) * 0.01111949 * cos(lat * (M_PI / 180.0));
      distM += sqrt(dLa * dLa + dLo * dLo);
    }
    prevLat = laE7; prevLon = loE7; havePrev = true; totalPts++;

    if (s_trailN < TRAIL_MAX) s_trail[s_trailN++] = {laE7, loE7};
    else if ((totalPts & 3) == 0) {
      // Keep decimated points across long days
      for (uint8_t k = 1; k < TRAIL_MAX; k += 2) s_trail[k / 2] = s_trail[k];
      s_trailN = TRAIL_MAX / 2;
      s_trail[s_trailN++] = {laE7, loE7};
    }
  }
  f.close();

  if (s_trailN > 0) {
    s_lat = (double)s_trail[s_trailN - 1].latE7 * 1e-7;
    s_lon = (double)s_trail[s_trailN - 1].lonE7 * 1e-7;
    s_followGps = false;
    syncVisibleTiles();
    ui_copy(s_timelineLabel, sizeof(s_timelineLabel), filename);
    char* dot = strrchr(s_timelineLabel, '.'); if (dot) *dot = '\0';
    char msg[40];
    snprintf(msg, sizeof(msg), "%.1f km  max %.0f km/h", distM / 1000.0, (double)maxSpd);
    ui_toast(msg, Theme::OK, 3000);
  } else {
    ui_toast("Track has 0 points", Theme::WARN, 1800);
  }
}

static void recordTrailPoint(const GpsData& g) {
  if (!g.fixValid) return;
  if (s_trailN > 0) {
    const int32_t dlat = g.latE7 - s_trail[s_trailN - 1].latE7;
    const int32_t dlon = g.lonE7 - s_trail[s_trailN - 1].lonE7;
    if ((dlat < 0 ? -dlat : dlat) < 400 && (dlon < 0 ? -dlon : dlon) < 400) return;
  }
  if (s_trailN >= TRAIL_MAX) {
    memmove(&s_trail[0], &s_trail[1], sizeof(TrailPt) * (TRAIL_MAX - 1));
    s_trailN = TRAIL_MAX - 1;
  }
  s_trail[s_trailN++] = {g.latE7, g.lonE7};
}

static void removeTree(const char* path, uint8_t depth) {
  if (depth > 5) return;
  File dir = SD.open(path);
  if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return; }
  for (;;) {
    File f = dir.openNextFile();
    if (!f) break;
    char child[64]; snprintf(child, sizeof(child), "%s/%s", path, sd_baseName(f.name()));
    const bool isDir = f.isDirectory(); f.close();
    if (isDir) removeTree(child, (uint8_t)(depth + 1)); else SD.remove(child);
    delay(1);
  }
  dir.close(); SD.rmdir(path);
}

static void centerOnGps() {
  const GpsData& g = gps_data();
  if (gps_hasFix(millis())) {
    s_lat = (double)g.latE7 * 1e-7; s_lon = (double)g.lonE7 * 1e-7;
    s_followGps = true; scheduleSave(); syncVisibleTiles();
    ui_toast("Centered on GPS", Theme::OK, 1400);
  } else {
    s_lat = MAP_DEFAULT_LAT; s_lon = MAP_DEFAULT_LON;
    s_followGps = false; scheduleSave(); syncVisibleTiles();
    ui_toast("No GPS fix - Patna view", Theme::WARN, 1800);
  }
}

static void panBy(int16_t dxPx, int16_t dyPx) {
  double wx, wy;
  latLonToWorldPx(s_lat, s_lon, s_zoom, wx, wy);
  worldPxToLatLon(wx + dxPx, wy + dyPx, s_zoom, s_lat, s_lon);
  s_followGps = false; s_lastInputAt = millis(); scheduleSave(); syncVisibleTiles();
}

static void zoomBy(int8_t dz) {
  const int nz = (int)s_zoom + dz;
  if (nz < MAP_MIN_ZOOM || nz > MAP_MAX_ZOOM) return;
  s_zoom = (uint8_t)nz; s_lastInputAt = millis(); clearFailed(); scheduleSave(); syncVisibleTiles();
}

// ---------------------------------------------------------------------
//  Public Lifecycle
// ---------------------------------------------------------------------
bool map_busy() { return s_bgState == MBG_RUN; }

void map_clearCache() {
  s_areaActive = false;
  closeVisibleTiles();
  if (sd_ready()) removeTree(MAP_CACHE_DIR, 0);
  clearFailed();
  syncVisibleTiles();
}

void map_init() {
  if (s_inited) return;
  s_inited = true;
  closeVisibleTiles();
  clearFailed();
  Preferences p;
  if (p.begin("baseos", false)) {
    const double lat = p.getDouble("m_lat", MAP_DEFAULT_LAT);
    const double lon = p.getDouble("m_lon", MAP_DEFAULT_LON);
    if (!isnan(lat) && !isnan(lon) && lat >= -85.1 && lat <= 85.1 && lon >= -180.1 && lon <= 180.1) { s_lat = lat; s_lon = lon; }
    const uint8_t z = p.getUChar("m_z", 14);
    if (z >= MAP_MIN_ZOOM && z <= MAP_MAX_ZOOM) s_zoom = z;
    s_auto20On = p.getBool("m_auto20", true);
    const uint8_t st = p.getUChar("m_st", MS_STREET);
    if (st < MS_COUNT) s_style = st;
    p.end();
  }
}

void map_enter() {
  map_init();
  s_view = MV_MAP;
  ui_menuClear(s_menu);
  s_status[0] = '\0';
  clearFailed();
  if (!s_stripTile) s_stripTile = reinterpret_cast<uint16_t*>(malloc((size_t)TILE_SZ * STRIP_H * 2));
  const GpsData& g = gps_data();
  if (gps_hasFix(millis()) && s_followGps) { s_lat = (double)g.latE7 * 1e-7; s_lon = (double)g.lonE7 * 1e-7; }
  syncVisibleTiles();
}

void map_leave() {
  closeVisibleTiles();
  if (s_stripTile) { free(s_stripTile); s_stripTile = nullptr; }
  if (s_saveDue) savePrefsNow();
}

// Safely finishes Core 0 network completions on Core 1 (called from map_tick AND global loop!)
void map_bgTick(uint32_t now) {
  if (s_bgState == MBG_TILE_OK) {
    s_bgState = MBG_IDLE;
    const bool ok = decodeRamJpgToSd(s_bgJpg, s_bgJpgLen, s_bgStyle, s_bgZ, s_bgTx, s_bgTy);
    if (s_bgJpg) { free(s_bgJpg); s_bgJpg = nullptr; }
    s_bgJpgLen = 0;
    if (!ok) { markFailed(s_bgStyle, s_bgZ, s_bgTx, s_bgTy, now); if (s_bgIsArea) s_areaFailed++; }
    if (s_stripTile) syncVisibleTiles(); // only reopen handles if Map is currently active
    s_status[0] = '\0';
  } else if (s_bgState == MBG_TILE_ERR) {
    s_bgState = MBG_IDLE;
    if (s_bgJpg) { free(s_bgJpg); s_bgJpg = nullptr; }
    s_bgJpgLen = 0;
    markFailed(s_bgStyle, s_bgZ, s_bgTx, s_bgTy, now);
    if (s_bgIsArea) s_areaFailed++;
    s_status[0] = '\0';
  } else if (s_bgState == MBG_SEARCH_OK) {
    s_bgState = MBG_IDLE;
    s_searching = false;
    if (s_bgSearchBuf) {
      parseNominatim(s_bgSearchBuf, s_bgSearchLen);
      free(s_bgSearchBuf); s_bgSearchBuf = nullptr; s_bgSearchLen = 0;
    }
    s_searchErr[0] = '\0';
    if (s_hitCount == 0) ui_copy(s_searchErr, sizeof(s_searchErr), "No places found");
  } else if (s_bgState == MBG_SEARCH_ERR) {
    s_bgState = MBG_IDLE;
    s_searching = false;
    if (s_bgSearchBuf) { free(s_bgSearchBuf); s_bgSearchBuf = nullptr; s_bgSearchLen = 0; }
    ui_copy(s_searchErr, sizeof(s_searchErr), "Search failed (check Wi-Fi)");
  }
}

bool map_tick(uint32_t now) {
  if (s_saveDue && (int32_t)(now - s_saveAt) >= 0) savePrefsNow();

  bool dirty = false;
  const uint8_t preBg = s_bgState;
  map_bgTick(now);
  if (preBg != s_bgState) dirty = true;

  // GPS updates & automatic 20 km offline caching on first GPS fix while on Wi-Fi
  const GpsData& g = gps_data();
  if (gps_hasFix(now) && g.fixSeq != s_lastGpsSeq) {
    s_lastGpsSeq = g.fixSeq;
    s_lastFixLat = g.latE7; s_lastFixLon = g.lonE7; s_lastFixAt = now;
    if (!s_timelineLabel[0]) recordTrailPoint(g);
    if (s_followGps) { s_lat = (double)g.latE7 * 1e-7; s_lon = (double)g.lonE7 * 1e-7; syncVisibleTiles(); }
    if (s_auto20On && !s_auto20Done && wifi_connected() && sd_ready() && !s_areaActive) {
      s_auto20Done = true;
      startSave20Km((double)g.latE7 * 1e-7, (double)g.lonE7 * 1e-7);
    }
    dirty = true;
  }

  if (s_view == MV_SEARCH_IN) {
    if (s_t9.tick(millis())) dirty = true;
    return dirty;
  }
  if (s_view != MV_MAP || s_menu.active) return dirty;
  if (!sd_ready() || !wifi_connected()) { s_status[0] = '\0'; return dirty; }
  if (s_bgState != MBG_IDLE || store_bgBusy()) return dirty;

  // Smooth pan-settle window (180 ms) so rapid D-pad panning never stutters
  if (s_lastInputAt != 0 && (uint32_t)(now - s_lastInputAt) < 180) return dirty;

  // Priority 1: Any missing tile in current 2x2 viewport (center tile first!)
  double wx, wy;
  latLonToWorldPx(s_lat, s_lon, s_zoom, wx, wy);
  const int32_t ctx = wrapTileX((int32_t)floor(wx / (double)TILE_SZ), s_zoom);
  const int32_t cty = (int32_t)floor(wy / (double)TILE_SZ);

  int8_t pick = -1;
  for (uint8_t i = 0; i < 4; i++) {
    if (!s_vis[i].used || s_vis[i].exists) continue;
    if (isFailedRecent(s_vis[i].style, s_vis[i].z, s_vis[i].tx, s_vis[i].ty, now)) continue;
    if (s_vis[i].tx == ctx && s_vis[i].ty == cty) { pick = (int8_t)i; break; }
    if (pick < 0) pick = (int8_t)i;
  }
  if (pick >= 0) {
    if (launchBgTile(s_vis[pick].style, s_vis[pick].z, s_vis[pick].tx, s_vis[pick].ty, false)) {
      snprintf(s_status, sizeof(s_status), "Loading Z%u..", (unsigned)s_zoom);
      return true;
    }
  }

  // Priority 2: Background 20 km x 20 km offline pack
  if (s_areaActive) {
    uint8_t az = 0; int32_t ax = 0, ay = 0;
    if (nextAreaTile(az, ax, ay)) {
      if (launchBgTile(s_areaStyle, az, ax, ay, true)) {
        snprintf(s_status, sizeof(s_status), "20km %u/%u", (unsigned)s_areaDone, (unsigned)s_areaTotal);
        return true;
      }
    } else if (!s_areaActive) {
      s_status[0] = '\0';
      return true;
    }
  }
  return dirty;
}

bool map_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  // ---- Search T9 input screen ----
  if (s_view == MV_SEARCH_IN) {
    const bool emptyBefore = (s_t9.length() == 0);
    if ((jp & KEY_BACK) && emptyBefore && !(lp & KEY_BACK)) { s_view = MV_MAP; return true; }
    if (jp & KEY_HASH) { s_t9.cycleMode(); return true; }
    bool dirty = s_t9.process(jp & ~KEY_HASH, lp, now);
    if (jp & (KEY_SELECT | KEY_ACTION)) {
      if (s_t9.length() == 0) { ui_toast("Type place name", Theme::WARN, 1500); return true; }
      if (!wifi_connected())  { ui_toast("Connect Wi-Fi to search", Theme::WARN, 1800); return true; }
      s_hitCount = 0; s_hitSel = 0; s_searchErr[0] = '\0'; s_searching = true;
      s_view = MV_SEARCH_RES;
      if (!launchBgSearch(s_t9.text())) { s_searching = false; ui_copy(s_searchErr, sizeof(s_searchErr), "Busy, press OK to retry"); }
      return true;
    }
    return dirty;
  }

  // ---- Search results screen ----
  if (s_view == MV_SEARCH_RES) {
    if (jp & KEY_BACK) { s_view = MV_MAP; return true; }
    if (!s_searching && s_hitCount > 0) {
      if ((jpr & KEY_DOWN) && s_hitSel + 1 < s_hitCount) { s_hitSel++; return true; }
      if ((jpr & KEY_UP) && s_hitSel > 0)                { s_hitSel--; return true; }
      if (jp & (KEY_SELECT | KEY_ACTION)) {
        const SearchHit& h = s_hits[s_hitSel];
        s_lat = h.lat; s_lon = h.lon; s_zoom = 14; s_followGps = false;
        s_pinValid = true; s_pinLat = h.lat; s_pinLon = h.lon;
        ui_copy(s_pinName, sizeof(s_pinName), h.name);
        char* comma = strchr(s_pinName, ','); if (comma) *comma = '\0';
        s_view = MV_MAP;
        clearFailed(); scheduleSave(); syncVisibleTiles();
        ui_toast(s_pinName, Theme::OK, 2000);
        return true;
      }
    } else if (!s_searching && (jp & (KEY_SELECT | KEY_ACTION))) {
      s_searching = true; s_searchErr[0] = '\0';
      if (!launchBgSearch(s_t9.text())) s_searching = false;
      return true;
    }
    return false;
  }

  // ---- Timeline day list screen ----
  if (s_view == MV_TIMELINE) {
    if (jp & KEY_BACK) { s_view = MV_MAP; return true; }
    if (s_tlCount > 0) {
      if ((jpr & KEY_DOWN) && s_tlSel + 1 < s_tlCount) { s_tlSel++; if (s_tlSel >= s_tlTop + UI_LIST_ROWS) s_tlTop = (uint8_t)(s_tlSel - UI_LIST_ROWS + 1); return true; }
      if ((jpr & KEY_UP) && s_tlSel > 0)               { s_tlSel--; if (s_tlSel < s_tlTop) s_tlTop = s_tlSel; return true; }
      if (jp & (KEY_SELECT | KEY_ACTION)) {
        loadTimelineRoute(s_tlFiles[s_tlSel]);
        s_view = MV_MAP;
        return true;
      }
    }
    return false;
  }

  // ---- Map MENU sheet ----
  if (s_menu.active) {
    const int8_t r = ui_menuHandle(s_menu, jp);
    if (r == -3) { sys_lock(); return true; }
    if (r == -2) return jp != 0;
    if (r == MM_SEARCH) {
      s_t9.begin(s_query, sizeof(s_query)); s_t9.clear(); s_t9.setMode(T9_LOWER);
      s_view = MV_SEARCH_IN;
    } else if (r == MM_SAVE_20KM) {
      if (s_areaActive) { s_areaActive = false; s_status[0] = '\0'; ui_toast("20km save stopped", Theme::WARN, 1600); }
      else startSave20Km(s_lat, s_lon);
    } else if (r == MM_AUTO20) {
      s_auto20On = !s_auto20On;
      if (s_auto20On) s_auto20Done = false;                    // starts on the next GPS fix
      else { s_areaActive = false; s_status[0] = '\0'; }      // also stops a running download
      scheduleSave();
      ui_toast(s_auto20On ? "Auto 20km on" : "Auto 20km off", Theme::ACCENT, 1600);
    } else if (r == MM_TIMELINE) {
      loadTimelineList();
      s_view = MV_TIMELINE;
    } else if (r == MM_TRACK) {
      gpslog_setEnabled(!gpslog_enabled());
      if (gpslog_enabled()) s_timelineLabel[0] = '\0';
      ui_toast(gpslog_enabled() ? "Keep timeline: ON" : "Keep timeline: OFF", gpslog_enabled() ? Theme::OK : Theme::TEXT_DIM, 1800);
    } else if (r == MM_RECENTER) {
      centerOnGps();
    } else if (r == MM_STYLE) {
      s_style = (uint8_t)((s_style + 1) % MS_COUNT);
      clearFailed(); scheduleSave(); syncVisibleTiles();
      ui_toast(STYLE_NAME[s_style], Theme::ACCENT, 1400);
    } else if (r == MM_GPS_STATUS) {
      nav.target = NAV_SETTINGS; nav.param = 5;
    } else if (r == MM_GPS_SETTINGS) {
      nav.target = NAV_SETTINGS; nav.param = 4;
    }
    return true;
  }

  // ---- Active Map controls (smooth 32 px pan step!) ----
  bool dirty = false;
  static constexpr int16_t PAN_STEP = 32;
  if (jpr & KEY_UP)    { panBy(0, -PAN_STEP); dirty = true; }
  if (jpr & KEY_DOWN)  { panBy(0,  PAN_STEP); dirty = true; }
  if (jpr & KEY_LEFT)  { panBy(-PAN_STEP, 0); dirty = true; }
  if (jpr & KEY_RIGHT) { panBy( PAN_STEP, 0); dirty = true; }

  if (jp & KEY_HASH)   { zoomBy(1);  dirty = true; }
  if (jp & KEY_STAR)   { zoomBy(-1); dirty = true; }
  if (jp & KEY_0) {
    s_style = (uint8_t)((s_style + 1) % MS_COUNT);
    clearFailed(); scheduleSave(); syncVisibleTiles();
    ui_toast(STYLE_NAME[s_style], Theme::ACCENT, 1400);
    dirty = true;
  }
  if (jp & KEY_T9_5) {
    // Quick shortcut '5' opens Place Search!
    s_t9.begin(s_query, sizeof(s_query)); s_t9.clear(); s_t9.setMode(T9_LOWER);
    s_view = MV_SEARCH_IN;
    return true;
  }
  if (jp & KEY_SELECT) { centerOnGps(); dirty = true; }
  if (jp & KEY_ACTION) {
    gpslog_setEnabled(!gpslog_enabled());
    ui_toast(gpslog_enabled() ? "Keep timeline: ON" : "Keep timeline: OFF", gpslog_enabled() ? Theme::OK : Theme::TEXT_DIM, 1800);
    dirty = true;
  }
  if (jp & KEY_MENU) {
    ui_menuClear(s_menu);
    ui_menuAdd(s_menu, MM_SEARCH, "Search place (5)");
    ui_menuAdd(s_menu, MM_SAVE_20KM, s_areaActive ? "Stop 20km download" : "Save 20km offline");
    ui_menuAdd(s_menu, MM_TIMELINE, "View timeline");
    ui_menuAdd(s_menu, MM_TRACK, gpslog_enabled() ? "Keep timeline: On" : "Keep timeline: Off");
    char lbl[20]; snprintf(lbl, sizeof(lbl), "Layer: %s", STYLE_NAME[(s_style + 1) % MS_COUNT]);
    ui_menuAdd(s_menu, MM_STYLE, lbl);
    ui_menuAdd(s_menu, MM_RECENTER, "Recenter GPS");
    ui_menuAdd(s_menu, MM_AUTO20, s_auto20On ? "Auto 20km: On" : "Auto 20km: Off");
    ui_menuAdd(s_menu, MM_GPS_SETTINGS, "GPS & time");
    ui_menuOpen(s_menu);
    dirty = true;
  }
  if (jp & KEY_BACK) { nav.target = NAV_HOME; dirty = true; }
  return dirty;
}

// ---------------------------------------------------------------------
//  Rendering (Bulk 16-row SD strip read -> ~10x faster panning!)
// ---------------------------------------------------------------------
static void drawPlaceholder(StripCanvas& c, int16_t x0, int16_t y0, int16_t w, int16_t h) {
  c.fillRect(x0, y0, w, h, Theme::BG);
  for (int16_t y = y0; y < y0 + h; y++) if ((y & 31) == 0) c.drawFastHLine(x0, y, w, Theme::SURFACE_HI);
  for (int16_t x = (x0 + 31) & ~31; x < x0 + w; x += 32) c.drawFastVLine(x, y0, h, Theme::SURFACE_HI);
}

static void drawChip(StripCanvas& c, int16_t x, int16_t y, int16_t w, int16_t h) {
  c.fillRoundRect(x, y, w, h, 6, Theme::SURFACE);
  c.drawRoundRect(x, y, w, h, 6, Theme::BORDER);
}

static void drawScaleChip(StripCanvas& c) {
  if (!c.intersects(218, 18)) return;
  const double mPerPx = 156543.03392 * cos(s_lat * (M_PI / 180.0)) / (double)tilesAt(s_zoom);
  static const double kSteps[] = {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000, 50000, 100000, 200000, 500000};
  double meters = kSteps[0]; int16_t barPx = 38;
  for (uint8_t i = 0; i < sizeof(kSteps) / sizeof(kSteps[0]); i++) {
    const double px = kSteps[i] / (mPerPx > 0.01 ? mPerPx : 0.01);
    if (px >= 30.0 && px <= 76.0) { meters = kSteps[i]; barPx = (int16_t)(px + 0.5); break; }
  }
  char lbl[14];
  if (meters >= 1000.0) snprintf(lbl, sizeof(lbl), "%.0f km", meters / 1000.0);
  else snprintf(lbl, sizeof(lbl), "%.0f m", meters);
  const int16_t bw = (int16_t)(barPx + 12);
  drawChip(c, 4, 220, bw, 16);
  ui_textCentered(c, (int16_t)(4 + bw / 2), 222, 1, Theme::TEXT, lbl);
  c.drawFastHLine(10, 232, barPx, Theme::TEXT);
  c.drawFastVLine(10, 230, 3, Theme::TEXT);
  c.drawFastVLine((int16_t)(10 + barPx - 1), 230, 3, Theme::TEXT);
}

void map_draw(StripCanvas& c) {
  if (s_view == MV_SEARCH_IN) {
    c.fillScreen(Theme::BG); ui_statusBar(c, nullptr);
    ui_header(c, "Search place", s_t9.modeLabel());
    if (c.intersects(48, 32)) ui_focusRect(c, 8, 48, 224, 32, 8);
    char shown[38]; snprintf(shown, sizeof(shown), "%s_", s_t9.text());
    char fit[28]; ui_fitTail(shown, fit, sizeof(fit), 22);
    ui_label(c, 16, 56, Theme::TEXT, fit);
    ui_info(c, 92, "Type city, road or landmark (e.g. Patna)");
    ui_info(c, 108, "2-9 letters   0 space   # mode");
    ui_info(c, 122, "OK search   BACK delete / cancel");
    ui_softkeys(c, "# Mode", "Search", s_t9.length() ? "Delete" : "Cancel");
    return;
  }
  if (s_view == MV_SEARCH_RES) {
    c.fillScreen(Theme::BG); ui_statusBar(c, nullptr);
    ui_header(c, "Search results", s_searching ? "Searching.." : "OSM");
    if (s_searching) ui_labelCentered(c, TFT_W / 2, 108, Theme::ACCENT, "Searching online...", true);
    else if (s_hitCount == 0) ui_labelCentered(c, TFT_W / 2, 108, Theme::WARN, s_searchErr[0] ? s_searchErr : "No results");
    else {
      for (uint8_t i = 0; i < s_hitCount && i < UI_LIST_ROWS; i++) {
        ui_rowAt(c, (int16_t)(40 + i * UI_ROW_H), s_hits[i].name, "", i == s_hitSel, Theme::TEXT_DIM, true);
      }
    }
    ui_softkeys(c, "", s_hitCount ? "Go" : (s_searching ? "" : "Retry"), "Back");
    return;
  }
  if (s_view == MV_TIMELINE) {
    c.fillScreen(Theme::BG); ui_statusBar(c, nullptr);
    ui_header(c, "Timeline", gpslog_enabled() ? "REC" : "Tracks");
    if (s_tlCount == 0) {
      ui_labelCentered(c, TFT_W / 2, 98, Theme::TEXT_DIM, "No saved timelines");
      ui_textCentered(c, TFT_W / 2, 122, 1, Theme::TEXT_DIM, "Turn on Keep timeline in MENU");
    } else {
      for (uint8_t r = 0; r < UI_LIST_ROWS; r++) {
        const uint8_t idx = (uint8_t)(s_tlTop + r); if (idx >= s_tlCount) break;
        ui_rowAt(c, (int16_t)(40 + r * UI_ROW_H), s_tlFiles[idx], "Show", idx == s_tlSel, Theme::ACCENT, true);
      }
      ui_scrollbar(c, 234, 42, UI_LIST_ROWS * UI_ROW_H - 4, s_tlCount, UI_LIST_ROWS, s_tlTop);
    }
    ui_softkeys(c, "", s_tlCount ? "View map" : "", "Back");
    return;
  }

  // ---- Main Full-Screen 0,0,240,240 Map ----
  c.fillScreen(Theme::BG);
  const int16_t sy0 = c.stripTop();
  const int16_t sy1 = (int16_t)(sy0 + STRIP_H);

  double wx, wy;
  latLonToWorldPx(s_lat, s_lon, s_zoom, wx, wy);
  const int32_t leftPx = (int32_t)floor(wx) - MAP_CX;
  const int32_t topPx  = (int32_t)floor(wy) - MAP_CY;
  const int32_t tx0 = (int32_t)floor((double)leftPx / (double)TILE_SZ);
  const int32_t ty0 = (int32_t)floor((double)topPx  / (double)TILE_SZ);
  const int32_t maxT = tilesAt(s_zoom);
  uint16_t* stripBuf = c.buffer();
  bool anyMissing = false;

  for (int32_t dy = 0; dy < 2; dy++) {
    const int32_t ty = ty0 + dy;
    const int32_t tileScreenY = ty * TILE_SZ - topPx;
    const int16_t cy0 = (int16_t)(tileScreenY > sy0 ? tileScreenY : sy0);
    const int16_t cy1 = (int16_t)((tileScreenY + TILE_SZ) < sy1 ? (tileScreenY + TILE_SZ) : sy1);
    if (cy1 <= cy0) continue;
    const uint16_t rows = (uint16_t)(cy1 - cy0);

    for (int32_t dx = 0; dx < 2; dx++) {
      const int32_t rawTx = tx0 + dx;
      const int32_t tx = wrapTileX(rawTx, s_zoom);
      const int32_t tileScreenX = rawTx * TILE_SZ - leftPx;
      const int16_t cx0 = (int16_t)(tileScreenX > 0 ? tileScreenX : 0);
      const int16_t cx1 = (int16_t)((tileScreenX + TILE_SZ) < TFT_W ? (tileScreenX + TILE_SZ) : TFT_W);
      if (cx1 <= cx0) continue;

      OpenTile* ot = (ty >= 0 && ty < maxT) ? findOpenTile(tx, ty) : nullptr;
      if (!ot || !s_stripTile) {
        anyMissing = true;
        drawPlaceholder(c, cx0, cy0, (int16_t)(cx1 - cx0), (int16_t)rows);
        continue;
      }
      // ONE bulk SD seek+read for all `rows` (up to 16 rows) -> 16x fewer SD transactions!
      const uint32_t srcY0 = (uint32_t)((int32_t)cy0 - tileScreenY);
      const size_t bulkBytes = (size_t)rows * TILE_SZ * 2;
      if (ot->f.seek(srcY0 * (uint32_t)TILE_SZ * 2UL) &&
          ot->f.read(reinterpret_cast<uint8_t*>(s_stripTile), bulkBytes) == bulkBytes) {
        const int32_t srcX = (int32_t)cx0 - tileScreenX;
        const size_t copyBytes = (size_t)(cx1 - cx0) * 2;
        for (uint16_t r = 0; r < rows; r++) {
          memcpy(stripBuf + (size_t)(cy0 + r - sy0) * TFT_W + cx0,
                 s_stripTile + (size_t)r * TILE_SZ + srcX,
                 copyBytes);
        }
      } else {
        anyMissing = true;
        drawPlaceholder(c, cx0, cy0, (int16_t)(cx1 - cx0), (int16_t)rows);
      }
    }
  }

  // Status banner when tile is missing: "Loading..." when online, "Not saved at Z.." when offline
  if (anyMissing && c.intersects(140, 20)) {
    char nb[26];
    if (wifi_connected()) snprintf(nb, sizeof(nb), "Loading Z%u...", (unsigned)s_zoom);
    else                  snprintf(nb, sizeof(nb), "Not saved at Z%u", (unsigned)s_zoom);
    const int16_t nw = (int16_t)(ui_textWidth(nb, 1) + 12);
    drawChip(c, (int16_t)(TFT_W / 2 - nw / 2), 142, nw, 16);
    ui_textCentered(c, TFT_W / 2, 146, 1, wifi_connected() ? Theme::ACCENT : Theme::TEXT_DIM, nb);
  }

  // Timeline / live GPS breadcrumb polyline
  for (uint8_t i = 1; i < s_trailN; i++) {
    double p1x, p1y, p2x, p2y;
    latLonToWorldPx((double)s_trail[i - 1].latE7 * 1e-7, (double)s_trail[i - 1].lonE7 * 1e-7, s_zoom, p1x, p1y);
    latLonToWorldPx((double)s_trail[i].latE7 * 1e-7,     (double)s_trail[i].lonE7 * 1e-7,     s_zoom, p2x, p2y);
    c.drawLine((int16_t)(p1x - leftPx), (int16_t)(p1y - topPx), (int16_t)(p2x - leftPx), (int16_t)(p2y - topPx), Theme::ACCENT);
  }

  // Searched destination pin (red)
  if (s_pinValid) {
    double px, py;
    latLonToWorldPx(s_pinLat, s_pinLon, s_zoom, px, py);
    const int16_t sx = (int16_t)(px - leftPx), sy = (int16_t)(py - topPx);
    if (sx >= -12 && sx < TFT_W + 12 && sy >= -12 && sy < TFT_H + 12 && c.intersects(sy - 10, 24)) {
      c.fillCircle(sx, sy, 6, 0xFFFF);
      c.fillCircle(sx, sy, 4, Theme::ERR);
      if (s_pinName[0]) ui_textCentered(c, sx, (int16_t)(sy + 8), 1, Theme::ERR, s_pinName);
    }
  }

  // Live GPS solid dot (or hollow last-fix dot with age)
  const uint32_t now = millis();
  const GpsData& g = gps_data();
  if (gps_hasFix(now)) {
    double gx, gy; latLonToWorldPx((double)g.latE7 * 1e-7, (double)g.lonE7 * 1e-7, s_zoom, gx, gy);
    const int16_t px = (int16_t)(gx - leftPx), py = (int16_t)(gy - topPx);
    if (px >= -8 && px < TFT_W + 8 && py >= -8 && py < TFT_H + 8 && c.intersects(py - 7, 15)) {
      c.fillCircle(px, py, 6, 0xFFFF); c.fillCircle(px, py, 4, Theme::ACCENT);
    }
  } else if (s_lastFixAt != 0) {
    double gx, gy; latLonToWorldPx((double)s_lastFixLat * 1e-7, (double)s_lastFixLon * 1e-7, s_zoom, gx, gy);
    const int16_t px = (int16_t)(gx - leftPx), py = (int16_t)(gy - topPx);
    if (px >= -8 && px < TFT_W + 8 && py >= -8 && py < TFT_H + 8 && c.intersects(py - 8, 24)) {
      c.drawCircle(px, py, 6, Theme::TEXT); c.drawCircle(px, py, 5, Theme::ACCENT);
    }
  }

  // Center reticle
  if (c.intersects(MAP_CY - 9, 19)) {
    c.drawCircle(MAP_CX, MAP_CY, 6, Theme::ACCENT);
    c.drawFastHLine(MAP_CX - 8, MAP_CY, 4, Theme::TEXT); c.drawFastHLine(MAP_CX + 5, MAP_CY, 4, Theme::TEXT);
    c.drawFastVLine(MAP_CX, MAP_CY - 8, 4, Theme::TEXT); c.drawFastVLine(MAP_CX, MAP_CY + 5, 4, Theme::TEXT);
  }

  // 4 Opaque HUD Chips (Top-left: GPS, Top-right: Battery+REC, Bottom-left: Scale/20km, Bottom-right: Zoom)
  if (c.intersects(4, 16)) {
    char gb[22];
    if (gps_hasFix(now))         snprintf(gb, sizeof(gb), "GPS %us %.1f", (unsigned)g.sats, (double)g.hdop);
    else if (gps_receiving(now)) ui_copy(gb, sizeof(gb), "No fix");
    else                         ui_copy(gb, sizeof(gb), "No GPS");
    const int16_t gw = (int16_t)(ui_textWidth(gb, 1) + 10);
    drawChip(c, 4, 4, gw, 16);
    ui_text(c, 9, 8, 1, gps_hasFix(now) ? Theme::OK : Theme::TEXT_DIM, gb);

    char sb[16];
    if (gShared.batteryPct >= 0) snprintf(sb, sizeof(sb), "%d%%", (int)gShared.batteryPct);
    else ui_copy(sb, sizeof(sb), "USB");
    const bool rec = gpslog_enabled();
    const int16_t sw = (int16_t)(ui_textWidth(sb, 1) + (rec ? 34 : 12));
    const int16_t sx = (int16_t)(TFT_W - sw - 4);
    drawChip(c, sx, 4, sw, 16);
    ui_text(c, (int16_t)(sx + 6), 8, 1, Theme::TEXT, sb);
    if (rec) { c.fillCircle((int16_t)(sx + sw - 24), 12, 3, Theme::ERR); ui_text(c, (int16_t)(sx + sw - 19), 8, 1, Theme::ERR, "REC"); }
  }
  if (c.intersects(218, 18)) {
    if (s_status[0]) {
      const int16_t pw = (int16_t)(ui_textWidth(s_status, 1) + 12);
      drawChip(c, 4, 220, pw, 16);
      ui_text(c, 10, 224, 1, Theme::ACCENT, s_status);
    } else drawScaleChip(c);

    char zb[12]; snprintf(zb, sizeof(zb), "Z%u %c", (unsigned)s_zoom, STYLE_NAME[s_style][0]);
    const int16_t zw = (int16_t)(ui_textWidth(zb, 1) + 12);
    const int16_t zx = (int16_t)(TFT_W - zw - 4);
    drawChip(c, zx, 220, zw, 16);
    ui_text(c, (int16_t)(zx + 6), 224, 1, Theme::TEXT, zb);
  }
  if (s_menu.active) ui_menuDraw(c, s_menu);
}
