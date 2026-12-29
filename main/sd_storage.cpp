#include <SD.h>
#include <Preferences.h>
#include "sd_storage.h"

static bool        s_ready = false;
static uint32_t    s_mb = 0;
static const char* s_type = "?";

bool sd_mount() {
  SD.end();
  s_ready = false;
  s_mb = 0;

  SPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);   // VSPI
  if (!SD.begin(PIN_SD_CS, SPI, SD_SPI_HZ)) return false;

  const uint8_t t = SD.cardType();
  if (t == CARD_NONE) {
    SD.end();
    return false;
  }
  s_type = (t == CARD_MMC) ? "MMC" : (t == CARD_SD) ? "SDSC" : (t == CARD_SDHC) ? "SDHC" : "?";
  s_mb = (uint32_t)(SD.cardSize() >> 20);
  s_ready = true;

  if (!SD.exists(APPS_DIR)) SD.mkdir(APPS_DIR);
  return true;
}

bool sd_ready() { return s_ready; }

bool sd_probe() {
  if (!s_ready) return false;
  File root = SD.open("/");
  const bool ok = root && root.isDirectory();
  root.close();
  return ok;
}

void sd_markLost() {
  if (s_ready) {
    SD.end();
    s_ready = false;
  }
}

uint32_t    sd_sizeMb()   { return s_mb; }
const char* sd_typeName() { return s_type; }

const char* sd_baseName(const char* path) {
  if (!path) return "";
  const char* slash = strrchr(path, '/');   // older cores return the full path from name()
  return slash ? slash + 1 : path;
}

static uint64_t s_usedCache = 0;
static bool     s_usedKnown = false;

bool sd_usage(uint64_t& used, uint64_t& total, bool* known) {
  if (!sd_ready()) {
    s_usedKnown = false;
    if (known) *known = false;
    return false;
  }
  total = SD.totalBytes();
  if (!s_usedKnown) {                                   // first look since boot: try the value saved in NVS
    Preferences p;
    if (p.begin("baseos", false)) {
      if (p.getULong64("sd_tot", 0) == total && total > 0) {
        s_usedCache = p.getULong64("sd_used", 0);
        s_usedKnown = true;
      }
      p.end();
    }
  }
  used = s_usedCache;
  if (known) *known = s_usedKnown;
  return total > 0;
}

void sd_usageRefresh() {
  if (!sd_ready()) return;
  const uint64_t total = SD.totalBytes();
  s_usedCache = SD.usedBytes();                          // the slow part
  s_usedKnown = true;
  Preferences p;
  if (p.begin("baseos", false)) {
    p.putULong64("sd_tot", total);
    p.putULong64("sd_used", s_usedCache);
    p.end();
  }
}
