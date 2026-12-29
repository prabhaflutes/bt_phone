# AGENTS.md — BaseOS Permanent Hardware & Toolchain Rules

These rules are permanent constraints for every change in `prabhaflutes/bt_phone`. Do not violate them when fixing bugs, adding features, or refactoring.

## Hardware Target
- **Board / MCU:** ESP32 DevKit V1 (original `ESP32-D0WD`, dual-core Xtensa LX6 @ 240 MHz)
- **Memory:** 320 KB internal SRAM total (**NO PSRAM**), 4 MB SPI Flash
- **Partition layout (`partitions.csv`):**
  - `nvs`: `0x9000` (`0x5000` / 20 KB)
  - `otadata`: `0xe000` (`0x2000` / 8 KB)
  - `app0` (`ota_0`): `0x10000` (`0x280000` / 2.5 MB) — BaseOS Unified firmware
  - `app1` (`ota_1`): `0x290000` (`0x160000` / 1.375 MB) — secondary OTA slot (`APP_MAX_BYTES = 1441792UL`)

## Toolchain & Build
- **Framework:** ESP-IDF `v5.5` + `espressif/arduino-esp32 == 3.3.0` (`main/idf_component.yml`)
- **CI:** GitHub Actions (`.github/workflows/build.yml`, container `espressif/idf:v5.5`) producing `BaseOS_v4.2_merged.bin` (flash at `0x0`, 115200 baud) and `BaseOS_v4.2.bin`
- **Dependencies:** Do NOT introduce heavy libraries (no LVGL, no ArduinoJson, etc.). Keep the lightweight custom UI and parsers.

## Hard Rules
1. **Always-on Bluetooth Classic HFP at 240 MHz:** Keep `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y`, `CONFIG_BT_CLASSIC_ENABLED=y`, `CONFIG_BT_HFP_CLIENT_ENABLE=y`, `CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY=y`, `CONFIG_BT_BLE_ENABLED=n`, and Core 0 pinning (`CONFIG_BTDM_CTRL_PINNED_TO_CORE_0=y`, `CONFIG_BT_BLUEDROID_PINNED_TO_CORE_0=y`). Call `esp_bt_controller_mem_release(ESP_BT_MODE_BLE)` **once** before `esp_bt_controller_init()` to reclaim BLE controller memory. Never switch to ESP32-S3 or BLE-only APIs.
2. **No full-screen framebuffers:** Never allocate a full `240x240` RGB565 framebuffer (115,200 B). Always render via `StripCanvas` (`240x16`) and guard widget drawing with `c.intersects(y, h)`.
3. **No heap fragmentation:** Never use dynamic Arduino `String` or growing `std::vector` in loops or render/poll paths. Use fixed-size `char[]` buffers and avoid permanent large `.bss` arrays when a temporary buffer works.
4. **Locked GPIO safety:** Never use **GPIO 12** (flash voltage strapping pin). Never assign outputs to input-only pins (**GPIO 34, 35, 36, 39**). Do not alter existing pin assignments in `main/baseos_config.h` without explicit hardware confirmation.
5. **Missing-SD resilience (`sd_ready() == false`):** DevKit V1 may run with no SD card reader attached. Boot, Phone (HFP), Speed Dial (NVS), Alarms/Timer (NVS), Wi-Fi, and Web Mirror (`/`, `/fb`, `/key`) must work smoothly and crash-free when `sd_ready() == false`. Guard every `SD.*` call with `sd_ready()`.
6. **Conserve internal flash & SRAM:** Prefer `.bapp` SD apps (`Store_Apps/`) for extra utilities instead of growing native firmware flash/DRAM. Leave IRAM headroom for future LoRa integration (keep `CONFIG_ESP_WIFI_IRAM_OPT=n` and `CONFIG_ESP_WIFI_RX_IRAM_OPT=n` unless benchmarked otherwise).

## Locked Pin Reference (`main/baseos_config.h`)
| Subsystem | Pins |
| --- | --- |
| ST7789 Display (HSPI) | `SCK=14`, `MOSI=13`, `MISO=-1` (no GPIO 12), `CS=15`, `DC=2`, `RST=4`, `BLK=-1` |
| microSD (VSPI) / nRF24 | `SCK=18`, `MISO=19`, `MOSI=23`, `SD_CS=5`, `NRF_CSN=21` |
| I2S HFP Audio | `BCLK=25`, `WS=22`, `DOUT=17`, `DIN=39` (input-only), `SPK_SD=26`, `EAR_SD=27` |
| Shared I2C (PCF8575 / sensors) | `SDA=32`, `SCL=33` |
| GPS (UART2 RX-only) | `RX=16`, `TX=-1` |
| Battery ADC | `ADC=35` (input-only, ADC1_CH7) |

## Verification Before Pushing
- Confirm every `.cpp` in `main/` matches `main/CMakeLists.txt`.
- Confirm all `SD.*` calls are guarded by `sd_ready()`.
- Confirm `esp_bt_controller_mem_release(ESP_BT_MODE_BLE)` is called exactly once before `esp_bt_controller_init()`.
- Confirm GitHub Actions ESP-IDF v5.5 build succeeds with zero `iram0_0_seg` / `dram0_0_seg` overflows and fits comfortably inside `app0` (2.5 MB).
