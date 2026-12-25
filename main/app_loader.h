#pragma once
// =====================================================================
//  BaseOS Lite - app_loader.h  (v0.7.0)
//  Runs an app from the SD card: copies /apps/<file>.bin into an app slot
//  (ota_1, or ota_2 on the 3-slot partition table) with the ESP-IDF OTA API,
//  makes it the boot partition and restarts.
//
//  Safety:
//    * the image header (0xE9 magic, segment count, chip id) and the size
//      against the slot are checked BEFORE anything is erased
//    * esp_ota_end() validates the whole image before the boot partition
//      changes; on any error or BACK-cancel the boot partition is untouched
//    * refused in Safe Mode
//    * the app must call os_sdk_begin() first thing in setup() so the next
//      reset boots Base OS (ota_0) again (see os_sdk.h)
//
//  Launch record: gShared.reserved32[0..3] = {'LNCH' marker, CRC32 of the path,
//  image size, unix time or uptime seconds}; the full path is in NVS
//  ("baseos" / "last_app").
// =====================================================================
#include "ui_common.h"

// Blocking. Returns false on failure (reason in loader_error()); on success it
// restarts the chip and does not return.
//
// Instant resume: every app slot remembers (in NVS) the path + byte size of the .bin it holds. If the SD
// file still matches and force == false, nothing is erased or rewritten: the boot partition is simply
// switched to that slot and the chip restarts (~1 s, no flash wear). With the 3-slot partition table
// (partitions.csv: ota_0 = Lite, ota_1 + ota_2 = apps) TWO apps stay resident, e.g. map.bin and
// sync.bin, so going back and forth never re-flashes; a third app replaces the least recently used one.
// On the old dual-OTA table there is a single app slot and it behaves like before.
// Use force = true ("Force re-flash") after replacing a .bin with another file of the same size.
bool        loader_launch(const char* path, bool force = false);
void        loader_forgetCache(const char* path = nullptr);   // path == nullptr: forget whatever is cached
const char* loader_error();

bool        loader_busy();                 // true while flashing: draw loader_draw() instead of the screen
void        loader_draw(StripCanvas& c);
