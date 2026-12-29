#include <SD.h>
#include <Preferences.h>
#include <strings.h>
#include "app_registry.h"
#include "sd_storage.h"
#include "app_image.h"

static AppItem     s_apps[REG_MAX_APPS];
static uint8_t     s_count = 0;
static bool        s_sortRecent = false;
static bool        s_stale = true;
static uint32_t    s_useTick = 0;
static File        s_dir;
static bool        s_scanning = false;
static uint16_t    s_scanned = 0;
static char        s_dock[DOCK_SLOTS][36];
static bool        s_dockLoaded = false;
static WeatherSnap s_weather = {};

static bool isBappFile(const char* n) { const size_t l = strlen(n); return l > 5 && strcasecmp(n + l - 5, ".bapp") == 0; }
static bool isBinFile(const char* n)  { const size_t l = strlen(n); return l > 4 && strcasecmp(n + l - 4, ".bin") == 0; }

static void addBuiltin(const char* id, const char* name, UiIcon ic) {
  if (s_count >= REG_MAX_APPS) return;
  AppItem& a = s_apps[s_count++];
  memset(&a, 0, sizeof(a));
  ui_copy(a.id, sizeof(a.id), id);
  ui_copy(a.name, sizeof(a.name), name);
  a.kind  = AK_BUILTIN;
  a.icon  = ic;
  a.color = ui_iconColor(ic, id);
}

static void sortApps() {
  for (uint8_t i = 1; i < s_count; i++) {
    AppItem key = s_apps[i];
    int j = (int)i - 1;
    while (j >= 0) {
      bool swap = s_sortRecent
          ? ((s_apps[j].lastUsed != key.lastUsed) ? (s_apps[j].lastUsed < key.lastUsed) : (strcasecmp(s_apps[j].name, key.name) > 0))
          : (strcasecmp(s_apps[j].name, key.name) > 0);
      if (!swap) break;
      s_apps[j + 1] = s_apps[j];
      j--;
    }
    s_apps[j + 1] = key;
  }
}

static void seedBuiltins() {
  struct OldUse { char id[20]; uint32_t u; };
  OldUse old[10];
  uint8_t oldN = 0;
  for (uint8_t i = 0; i < s_count && oldN < 10; i++) {
    if (s_apps[i].kind == AK_BUILTIN) {
      ui_copy(old[oldN].id, sizeof(old[oldN].id), s_apps[i].id);
      old[oldN].u = s_apps[i].lastUsed;
      oldN++;
    }
  }
  s_count = 0;
  addBuiltin("builtin:phone",    "Phone",    UI_ICON_PHONE);
  addBuiltin("builtin:memos",    "Memos",    UI_ICON_TRACK);
  addBuiltin("builtin:clock",    "Alarms",   UI_ICON_STOPWATCH);
  addBuiltin("builtin:sos",      "SOS",      UI_ICON_NOTIF);
  addBuiltin("builtin:map",      "Map",      UI_ICON_MAP);
  addBuiltin("builtin:store",    "Store",    UI_ICON_STORE);
  addBuiltin("builtin:files",    "Files",    UI_ICON_FILES);
  addBuiltin("builtin:settings", "Settings", UI_ICON_SETTINGS);
  for (uint8_t i = 0; i < s_count; i++) {
    for (uint8_t k = 0; k < oldN; k++) if (strcmp(s_apps[i].id, old[k].id) == 0) { s_apps[i].lastUsed = old[k].u; break; }
  }
  sortApps();
}

static void saveDock() {
  Preferences p;
  if (!p.begin("baseos", false)) return;
  p.putBool("dock_ok", true);
  for (uint8_t i = 0; i < DOCK_SLOTS; i++) {
    char k[8]; snprintf(k, sizeof(k), "dock%u", (unsigned)i);
    p.putString(k, s_dock[i]);
  }
  p.end();
}

static void loadDock() {
  if (s_dockLoaded) return;
  s_dockLoaded = true;
  bool had = false;
  Preferences p;
  if (p.begin("baseos", false)) {
    had = p.getBool("dock_ok", false);
    if (had) {
      for (uint8_t i = 0; i < DOCK_SLOTS; i++) {
        char k[8]; snprintf(k, sizeof(k), "dock%u", (unsigned)i);
        s_dock[i][0] = '\0';
        p.getString(k, s_dock[i], sizeof(s_dock[i]));
      }
    }
    p.end();
  }
  if (!had) {
    ui_copy(s_dock[0], sizeof(s_dock[0]), "builtin:map");
    ui_copy(s_dock[1], sizeof(s_dock[1]), "builtin:phone");
    ui_copy(s_dock[2], sizeof(s_dock[2]), "builtin:store");
    ui_copy(s_dock[3], sizeof(s_dock[3]), "builtin:settings");
    saveDock();
  }
}

void reg_reloadWeatherCache() {
  memset(&s_weather, 0, sizeof(s_weather));
  if (!sd_ready()) return;
  File f = SD.open(APPS_DIR "/data/weather_cache.txt", FILE_READ);
  if (!f || f.isDirectory()) { if (f) f.close(); return; }
  char buf[96];
  const size_t r = f.readBytes(buf, sizeof(buf) - 1);
  f.close();
  buf[r] = '\0';
  char* p1 = strchr(buf, '|');
  if (!p1) return;
  *p1++ = '\0';
  char* p2 = strchr(p1, '|');
  if (p2) *p2++ = '\0';
  ui_copy(s_weather.temp, sizeof(s_weather.temp), buf);
  ui_copy(s_weather.cond, sizeof(s_weather.cond), p1);
  ui_copy(s_weather.updated, sizeof(s_weather.updated), p2 ? p2 : "Cached");
  s_weather.valid = (s_weather.temp[0] != '\0');
}
const WeatherSnap& reg_weatherCache() { return s_weather; }

void reg_init() { loadDock(); reg_reloadWeatherCache(); reg_scanStart(); }
void reg_markStale() { s_stale = true; }

void reg_scanStart() {
  if (s_scanning) s_dir.close();
  s_scanning = false; s_stale = false;
  seedBuiltins();
  if (!sd_ready()) return;
  s_dir = SD.open(APPS_DIR);
  if (!s_dir || !s_dir.isDirectory()) { if (s_dir) s_dir.close(); if (!sd_probe()) sd_markLost(); return; }
  s_scanned = 0; s_scanning = true;
}

bool reg_scanStep(uint8_t budget) {
  if (s_stale && !s_scanning) { reg_scanStart(); return true; }
  if (!s_scanning) return false;
  bool changed = false;
  for (uint8_t k = 0; k < budget; k++) {
    File f = s_dir.openNextFile();
    if (!f || ++s_scanned > 300) { s_dir.close(); s_scanning = false; sortApps(); return true; }
    if (f.isDirectory()) { f.close(); continue; }
    const char* nm = sd_baseName(f.name());
    f.close();
    const size_t len = strlen(nm);
    if (len == 0 || nm[0] == '.' || nm[0] == '_') continue;
    const bool bapp = isBappFile(nm), bin = isBinFile(nm);
    if (!bapp && !bin) continue;
    if (strcasecmp(nm, "sync.bin") == 0 || strcasecmp(nm, "syncapp.bin") == 0) continue;
    if (s_count >= REG_MAX_APPS) continue;
    AppItem& a = s_apps[s_count++];
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s:%s", bapp ? "bapp" : "bin", nm);
    ui_copy(a.file, sizeof(a.file), nm);
    ui_copy(a.name, sizeof(a.name), nm);
    char* dot = strrchr(a.name, '.');
    if (dot) *dot = '\0';
    if (a.name[0] >= 'a' && a.name[0] <= 'z') a.name[0] = (char)(a.name[0] - 32);
    a.kind = bapp ? AK_BAPP : AK_BIN;
    a.icon = ui_iconForAppId(a.id);
    a.color = ui_iconColor((UiIcon)a.icon, a.id);
    changed = true;
  }
  if (changed) sortApps();
  return changed;
}

bool reg_scanning() { return s_scanning; }
uint8_t reg_count() { return s_count; }
const AppItem& reg_item(uint8_t i) { static const AppItem empty = {}; return i < s_count ? s_apps[i] : empty; }

int8_t reg_findById(const char* id) {
  if (!id || !id[0]) return -1;
  for (uint8_t i = 0; i < s_count; i++) if (strcasecmp(s_apps[i].id, id) == 0) return (int8_t)i;
  return -1;
}
void reg_setSortRecent(bool recent) { s_sortRecent = recent; sortApps(); }
bool reg_sortRecent() { return s_sortRecent; }
void reg_recordUse(const char* id) {
  const int8_t idx = reg_findById(id);
  if (idx < 0) return;
  s_apps[idx].lastUsed = ++s_useTick;
  if (s_sortRecent) sortApps();
}

bool reg_launchItem(const AppItem& a, NavRequest& nav, bool force) {
  reg_recordUse(a.id);
  if (a.kind == AK_BUILTIN) {
    if (strcmp(a.id, "builtin:phone") == 0)    { nav.target = NAV_PHONE; nav.param = 0; return true; }
    if (strcmp(a.id, "builtin:memos") == 0)    { nav.target = NAV_MEMOS; return true; }
    if (strcmp(a.id, "builtin:clock") == 0)    { nav.target = NAV_TOOLS; return true; }
    if (strcmp(a.id, "builtin:sos") == 0)      { nav.target = NAV_SOS;   return true; }
    if (strcmp(a.id, "builtin:map") == 0)      { nav.target = NAV_MAP; return true; }
    if (strcmp(a.id, "builtin:store") == 0)    { nav.target = NAV_STORE; return true; }
    if (strcmp(a.id, "builtin:files") == 0)    { nav.target = NAV_FILES; return true; }
    if (strcmp(a.id, "builtin:settings") == 0) { nav.target = NAV_SETTINGS; nav.param = 0; return true; }
    return false;
  }
  const int n = snprintf(nav.path, sizeof(nav.path), "%s/%s", APPS_DIR, a.file);
  if (n <= 0 || (size_t)n >= sizeof(nav.path)) return false;
  nav.force = force;
  nav.target = (a.kind == AK_BAPP) ? NAV_RUN_BAPP : NAV_LAUNCH_APP;
  return true;
}

const char* dock_get(uint8_t slot) { return slot < DOCK_SLOTS ? s_dock[slot] : ""; }
void dock_set(uint8_t slot, const char* id) { if (slot >= DOCK_SLOTS) return; ui_copy(s_dock[slot], sizeof(s_dock[slot]), id ? id : ""); saveDock(); }
void dock_clear(uint8_t slot) { if (slot >= DOCK_SLOTS) return; s_dock[slot][0] = '\0'; saveDock(); }
void dock_swap(uint8_t a, uint8_t b) {
  if (a >= DOCK_SLOTS || b >= DOCK_SLOTS || a == b) return;
  char tmp[36]; ui_copy(tmp, sizeof(tmp), s_dock[a]); ui_copy(s_dock[a], sizeof(s_dock[a]), s_dock[b]); ui_copy(s_dock[b], sizeof(s_dock[b]), tmp);
  saveDock();
}
void dock_removeId(const char* id) {
  if (!id || !id[0]) return;
  bool ch = false;
  for (uint8_t i = 0; i < DOCK_SLOTS; i++) if (strcasecmp(s_dock[i], id) == 0) { s_dock[i][0] = '\0'; ch = true; }
  if (ch) saveDock();
}
int8_t dock_findEmpty() { for (uint8_t i = 0; i < DOCK_SLOTS; i++) if (!s_dock[i][0]) return (int8_t)i; return -1; }
int8_t dock_findId(const char* id) {
  if (!id || !id[0]) return -1;
  for (uint8_t i = 0; i < DOCK_SLOTS; i++) if (strcasecmp(s_dock[i], id) == 0) return (int8_t)i;
  return -1;
}
