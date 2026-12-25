#include <SD.h>
#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <time.h>
#include <strings.h>
#include "app_loader.h"
#include "app_image.h"
#include "busy_pump.h"
#include "gps_logger.h"
#include "sd_storage.h"
#include "shared_state.h"

static constexpr uint32_t LAUNCH_MARKER = 0x4C4E4348UL;   // 'LNCH'

static char s_err[44] = "";
static bool s_busy = false;
static char s_name[40] = "";
static int  s_pct = 0;
static char s_phase[28] = "";

const char* loader_error() { return s_err; }
bool loader_busy() { return s_busy; }

static bool fail(const char* msg) {
  ui_copy(s_err, sizeof(s_err), msg);
  s_busy = false;
  return false;
}

static void setPhase(const char* phase, int pct) {
  ui_copy(s_phase, sizeof(s_phase), phase);
  s_pct = pct;
}

// "/apps/<name>.bin", no sub-folders, no "..", short enough for the launcher
static bool pathOk(const char* p) {
  if (!p || strncmp(p, APPS_DIR "/", sizeof(APPS_DIR)) != 0) return false;
  const size_t n = strlen(p);
  if (n < 11 || n >= 64) return false;          // shortest: "/apps/a.bin"
  if (strcasecmp(p + n - 4, ".bin") != 0) return false;
  if (strstr(p, "..")) return false;
  return strchr(p + sizeof(APPS_DIR), '/') == nullptr;
}

void loader_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  char title[24], msg[40];
  ui_fitText(s_name, title, sizeof(title), 15);
  snprintf(msg, sizeof(msg), "%s", s_phase);
  ui_progressDraw(c, title[0] ? title : "Launching", msg, (int8_t)(s_pct < 0 ? -1 : (s_pct > 100 ? 100 : s_pct)));
  ui_softkeys(c, "", "", s_pct >= 100 ? "" : "CANCEL");
}

// ---------------------------------------------------------------------
//  App slots (2-slot LRU cache).
//  With the 3-slot partition table shipped in partitions.csv the flash holds  ota_0 = BaseOS Lite,
//  ota_1 + ota_2 = two apps (e.g. map.bin and sync.bin) at the same time. NVS "baseos" remembers
//  what each slot contains ("sNn" name, "sNs" size, "sNu" last-use tick), so launching an app that is
//  already resident takes ~1 s (no erase, no copy, no flash wear), and flashing a NEW app evicts the
//  least recently used slot. On the old 2-slot table (only ota_1) it behaves like the previous
//  single-slot instant-resume cache.
// ---------------------------------------------------------------------
static constexpr uint8_t MAX_SLOTS = 2;

struct Slot {
  const esp_partition_t* part;
  char     name[64];
  uint32_t size;
  uint32_t use;
};

static uint8_t loadSlots(Slot* sl) {
  const esp_partition_t* p1 = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
  const esp_partition_t* p2 = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_2, nullptr);
  const esp_partition_t* parts[MAX_SLOTS] = {p1, p2};
  uint8_t n = 0;
  Preferences p;
  const bool nvs = p.begin("baseos", false);
  for (uint8_t i = 0; i < MAX_SLOTS; i++) {
    if (!parts[i]) continue;
    Slot& s = sl[n];
    s.part = parts[i];
    s.name[0] = '\0';
    s.size = 0;
    s.use = 0;
    if (nvs) {
      char k[8];
      snprintf(k, sizeof(k), "s%un", (unsigned)(i + 1));
      p.getString(k, s.name, sizeof(s.name));
      snprintf(k, sizeof(k), "s%us", (unsigned)(i + 1));
      s.size = p.getUInt(k, 0);
      snprintf(k, sizeof(k), "s%uu", (unsigned)(i + 1));
      s.use = p.getUInt(k, 0);
    }
    n++;
  }
  if (nvs) p.end();
  return n;
}

static uint8_t slotIndex(const Slot& s) {               // 1 = ota_1, 2 = ota_2
  return s.part->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_2 ? 2 : 1;
}

static void slotWrite(const Slot& s, const char* name, uint32_t size, uint32_t use) {
  Preferences p;
  if (!p.begin("baseos", false)) return;
  char k[8];
  const unsigned n = slotIndex(s);
  snprintf(k, sizeof(k), "s%un", n);
  if (name && name[0]) p.putString(k, name); else p.remove(k);
  snprintf(k, sizeof(k), "s%us", n);
  p.putUInt(k, size);
  snprintf(k, sizeof(k), "s%uu", n);
  p.putUInt(k, use);
  p.end();
}

static uint32_t nextTick() {
  Preferences p;
  uint32_t t = 0;
  if (p.begin("baseos", false)) {
    t = p.getUInt("slot_tick", 0) + 1;
    p.putUInt("slot_tick", t);
    p.end();
  }
  return t ? t : 1;
}

void loader_forgetCache(const char* path) {
  Slot sl[MAX_SLOTS];
  const uint8_t n = loadSlots(sl);
  for (uint8_t i = 0; i < n; i++) {
    if (sl[i].name[0] && (path == nullptr || strcmp(sl[i].name, path) == 0)) slotWrite(sl[i], "", 0, 0);
  }
}

static void recordLaunch(const char* path, size_t size) {
  gShared.reserved32[0] = LAUNCH_MARKER;
  gShared.reserved32[1] = crc32_buf(path, strlen(path));
  gShared.reserved32[2] = (uint32_t)size;
  const time_t now = time(nullptr);
  gShared.reserved32[3] = (now > 1700000000L) ? (uint32_t)now : (uint32_t)(millis() / 1000UL);
  shared_seal();

  Preferences p;
  if (p.begin("baseos", false)) {
    p.putBytes("last_app", path, strlen(path) + 1);
    p.end();
  }
}

// The image is already in place and the boot partition is switched: restart. The last progress frame is
// already on the panel (busy_pump(true) is synchronous), so there is nothing to wait for.
static void restartNow() {
  Serial.flush();
  ESP.restart();
}

bool loader_launch(const char* path, bool force) {
  s_err[0] = '\0';
  s_busy = false;

  if (gShared.safeMode) return fail("Safe mode: apps disabled");
  if (!pathOk(path)) return fail("Bad app path");
  if (!sd_ready()) return fail("No SD card");

  // ---- 1. look at the file ----
  File f = SD.open(path, FILE_READ);
  if (!f || f.isDirectory()) {
    f.close();
    if (!sd_probe()) sd_markLost();
    return fail("Cannot open app file");
  }
  const size_t size = f.size();
  uint8_t hdr[24];
  const size_t hn = f.read(hdr, sizeof(hdr));
  const char* why = nullptr;
  if (size < 4096) { f.close(); return fail("File too small"); }
  if (!app_image_header_ok(hdr, hn, &why)) { f.close(); return fail(why ? why : "Bad image"); }

  // ---- 2. partitions: Base OS runs from ota_0; apps live in ota_1 / ota_2 ----
  const esp_partition_t* running = esp_ota_get_running_partition();
  if (!running || running->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_0) { f.close(); return fail("Base OS must run from ota_0"); }
  Slot sl[MAX_SLOTS];
  const uint8_t ns = loadSlots(sl);
  if (ns == 0) { f.close(); return fail("No app partition (ota_1)"); }

  gpslog_flushNow();                                   // do not lose track points across the restart
  ui_copy(s_name, sizeof(s_name), sd_baseName(path));

  // ---- 3a. instant resume: a slot already holds exactly this file ----
  int hit = -1;
  for (uint8_t i = 0; i < ns; i++) {
    if (sl[i].name[0] && strcmp(sl[i].name, path) == 0 && sl[i].size == (uint32_t)size) hit = i;
  }
  if (hit >= 0 && !force) {
    f.close();
    s_busy = true;
    setPhase("Resuming app...", 100);
    busy_pump(true);
    if (esp_ota_set_boot_partition(sl[hit].part) == ESP_OK) {   // also verifies the image in that slot
      slotWrite(sl[hit], path, (uint32_t)size, nextTick());
      recordLaunch(path, size);
      restartNow();
      return true;                                       // not reached
    }
    slotWrite(sl[hit], "", 0, 0);                        // not a valid image any more: flash it again
    sl[hit].name[0] = '\0';
    f = SD.open(path, FILE_READ);
    if (!f) { s_busy = false; return fail("Cannot open app file"); }
  }

  // ---- 3b. pick a slot: the one already holding this path (force), else an empty one, else the least
  //          recently used one that is big enough ----
  int victim = -1;
  uint32_t maxSlot = 0;
  for (uint8_t i = 0; i < ns; i++) {
    if (sl[i].part->size > maxSlot) maxSlot = sl[i].part->size;
    if (sl[i].part->size < size) continue;               // would not fit
    if (hit >= 0 && (int)i == hit) { victim = i; break; }
    if (victim < 0) { victim = i; continue; }
    const bool curEmpty = sl[victim].name[0] == '\0';
    const bool iEmpty = sl[i].name[0] == '\0';
    if (iEmpty && !curEmpty) victim = i;
    else if (iEmpty == curEmpty && sl[i].use < sl[victim].use) victim = i;
  }
  if (victim < 0) {
    f.close();
    char msg[44];
    snprintf(msg, sizeof(msg), "App too big (max %lu KB)", (unsigned long)(maxSlot >> 10));
    return fail(msg);
  }
  const esp_partition_t* target = sl[victim].part;

  // ---- 3c. flash it ----
  slotWrite(sl[victim], "", 0, 0);                       // the slot is about to change: forget what it held
  s_busy = true;
  setPhase("Preparing flash...", 0);
  busy_pump(true);

  f.seek(0);
  esp_ota_handle_t ota = 0;
  if (esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
    f.close();
    return fail("Flash prepare failed");
  }

  uint8_t buf[2048];
  size_t done = 0;
  setPhase("Flashing app...", 0);
  while (done < size) {
    size_t want = size - done;
    if (want > sizeof(buf)) want = sizeof(buf);
    const size_t r = f.read(buf, want);
    if (r == 0) {                                      // short read: card removed or file damaged
      esp_ota_abort(ota);
      f.close();
      if (!sd_probe()) sd_markLost();
      return fail("SD read error");
    }
    if (esp_ota_write(ota, buf, r) != ESP_OK) {
      esp_ota_abort(ota);
      f.close();
      return fail("Flash write failed");
    }
    done += r;
    delay(1);                                          // let IDLE0/IDLE1 reset task_wdt between sector erases
    s_pct = (int)(((uint64_t)done * 100) / size);
    if (busy_pump(false)) {                            // BACK: stop. Boot partition is still ota_0.
      esp_ota_abort(ota);
      f.close();
      return fail("Cancelled");
    }
  }
  f.close();

  setPhase("Verifying...", 100);
  busy_pump(true);
  delay(1);
  if (esp_ota_end(ota) != ESP_OK) return fail("Image check failed");           // checks the image
  if (esp_ota_set_boot_partition(target) != ESP_OK) return fail("Cannot select app slot");

  // ---- 4. record what the slot holds, then go ----
  slotWrite(sl[victim], path, (uint32_t)size, nextTick());
  recordLaunch(path, size);

  setPhase("Starting app...", 100);
  busy_pump(true);
  restartNow();
  return true;                                         // not reached
}
