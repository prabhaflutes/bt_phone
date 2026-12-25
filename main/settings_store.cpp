#include <Preferences.h>
#include <nvs_flash.h>
#include <esp_system.h>
#include "sdkconfig.h"
#if defined(CONFIG_BT_ENABLED)
#include "esp_bt.h"
#endif
#include "settings_store.h"
#include "shared_state.h"

static SettingsData s_d = {false, false};
static const char*  NS = "baseos";

static void putBool(const char* key, bool v) {
  Preferences p;
  if (p.begin(NS, false)) {
    p.putBool(key, v);
    p.end();
  }
}

void settings_load() {
  Preferences p;
  if (p.begin(NS, false)) {
    s_d.wifiOn = p.getBool("wifi_on", false);
    s_d.gpsLog = p.getBool("gps_log", false);
    p.end();
  }
}

const SettingsData& settings_get() { return s_d; }

void settings_setWifi(bool on)   { s_d.wifiOn = on;  putBool("wifi_on", on); }
void settings_setGpsLog(bool on) { s_d.gpsLog = on;  putBool("gps_log", on); }

void settings_releaseBluetoothRam() {
#if defined(CONFIG_BT_ENABLED)
  esp_bt_controller_mem_release(ESP_BT_MODE_BLE);      // keep BT Classic HFP active; release BLE RAM only
#endif
}

void settings_releaseBluetooth() {
  settings_releaseBluetoothRam();
  gShared.btEnabled = 1;
  shared_seal();
}

void settings_factoryReset() {
  nvs_flash_erase();
  nvs_flash_init();
  memset(&gShared, 0, sizeof(gShared));    // bad magic -> rebuilt on the next boot
  delay(100);
  esp_restart();
  while (true) { delay(1000); }            // not reached
}
