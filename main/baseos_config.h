#pragma once
// =====================================================================
//  BaseOS Unified - baseos_config.h  (v3.1.0)
//  Locked pinout, UI palette, key masks, timing constants.
//  (Named baseos_config.h on purpose: a plain "config.h" collides with library headers in ArduinoDroid.)
// =====================================================================
#include <Arduino.h>
#include <SPI.h>

#define BASEOS_VERSION_STR "4.0.0"
#define BASEOS_UNIFIED 1

// ---------------------------------------------------------------------
//  THE switch that decides how much RAM the OS keeps for itself
//    0 = handheld mode (default): NO Wi-Fi / lwIP / WebServer / SNTP code is linked or started.
//    1 = bench-test mode: minimal Wi-Fi STA (saved network, default "APK") + Web Mirror on port 80.
//  Real Wi-Fi work (scanner, password entry, App Store, NTP) lives in SyncApp (/apps/sync.bin).
// ---------------------------------------------------------------------
#ifndef BASEOS_DEV_WEBMIRROR
#define BASEOS_DEV_WEBMIRROR 1
#endif

// Network code (Wi-Fi manager, web mirror) is compiled only in dev web-mirror mode and in SyncApp.
#if BASEOS_DEV_WEBMIRROR || defined(BASEOS_SYNCAPP) || defined(BASEOS_UNIFIED)
#define BASEOS_NET 1
#else
#define BASEOS_NET 0
#endif

// SNTP (needs lwIP): on in dev web-mirror mode and always in SyncApp (which defines TIME_USE_NTP 1).
#ifndef TIME_USE_NTP
#define TIME_USE_NTP 1
#endif

// ---------------------------------------------------------------------
//  Test switches
// ---------------------------------------------------------------------
// 1 = scan the PCF8575 keypad. If the chip does not ACK on I2C the keypad
// simply reports "no keys" and the Serial Monitor fallback keeps working.
#ifndef KEYPAD_USE_HARDWARE
#define KEYPAD_USE_HARDWARE 1
#endif

// If colors look wrong / byte swapped, flip this.
#ifndef TFT_PIXELS_BIG_ENDIAN
#define TFT_PIXELS_BIG_ENDIAN 0
#endif

// ---------------------------------------------------------------------
//  Display: ST7789 240x240 on HSPI (BLK tied to 3.3V, no GPIO)   [BLK = PIN_TFT_BLK below]
// ---------------------------------------------------------------------
constexpr int8_t   PIN_TFT_SCK   = 14;
constexpr int8_t   PIN_TFT_MOSI  = 13;
constexpr int8_t   PIN_TFT_MISO  = -1;   // GPIO12 is a strapping pin: never use it
constexpr int8_t   PIN_TFT_CS    = 15;   // strapping pin, idles HIGH
constexpr int8_t   PIN_TFT_DC    = 2;    // strapping pin, no pull-ups on this wire
constexpr int8_t   PIN_TFT_RST   = 4;

constexpr uint16_t TFT_W         = 240;
constexpr uint16_t TFT_H         = 240;
constexpr uint8_t  STRIP_H       = 16;                 // 240x16 RGB565 = 7680 bytes (2x faster render)
constexpr uint8_t  STRIP_COUNT   = TFT_H / STRIP_H;    // 15
constexpr uint32_t TFT_SPI_HZ    = 40000000UL;
constexpr uint8_t  TFT_SPI_MODE  = SPI_MODE0;          // try SPI_MODE3 if blank
constexpr uint8_t  TFT_ROTATION  = 0;

static_assert(TFT_H % STRIP_H == 0, "TFT_H must be a multiple of STRIP_H");

// ---------------------------------------------------------------------
//  microSD on VSPI + nRF24 CSN guard
// ---------------------------------------------------------------------
constexpr int8_t   PIN_SD_SCK    = 18;
constexpr int8_t   PIN_SD_MISO   = 19;
constexpr int8_t   PIN_SD_MOSI   = 23;
constexpr int8_t   PIN_SD_CS     = 5;    // strapping pin, idles HIGH
constexpr int8_t   PIN_NRF_CSN   = 21;   // held HIGH so a future nRF24 stays deselected

// ---------------------------------------------------------------------
//  Integrated Bluetooth Classic HFP Audio (INMP441 Mic + Dual MAX98357A)
//  Conflict-free ESP32 DevKit V1 pinout (avoids I2C 32/33 & Bat ADC 35)
// ---------------------------------------------------------------------
#define BT_DEVICE_NAME            "BaseOS Handset"
constexpr int8_t   PIN_I2S_BCLK  = 25;   // shared SCK / BCLK
constexpr int8_t   PIN_I2S_WS    = 22;   // shared WS / LRC
constexpr int8_t   PIN_I2S_DOUT  = 17;   // MAX98357A DIN (UART2 TX unused)
constexpr int8_t   PIN_I2S_DIN   = 39;   // VN, input-only INMP441 SD (100k to GND)
constexpr int8_t   PIN_SPK_SD    = -1;   // optional Loudspeaker amp SD pin (-1 = always on)
constexpr int8_t   PIN_EAR_SD    = -1;   // optional Earpiece amp SD pin (-1 = always on)
// 4 MHz is reliable on breadboard / jumper wires. Use 20000000UL once the SD sits on the PCB.
constexpr uint32_t SD_SPI_HZ     = 4000000UL;

// ---------------------------------------------------------------------
//  Shared I2C bus (keypad now; QMC5883L 0x0D, MPU-6050 0x68 and
//  BMP280 0x76/0x77 later). All Wire calls must come from loop().
// ---------------------------------------------------------------------
constexpr int8_t   PIN_I2C_SDA        = 32;
constexpr int8_t   PIN_I2C_SCL        = 33;
constexpr uint32_t I2C_HZ             = 400000UL;
constexpr uint16_t I2C_TIMEOUT_MS     = 10;      // a stuck bus costs at most this per call

// ---------------------------------------------------------------------
//  Keypad: ONE PCF8575 (16-bit expander), 4x6 matrix + 2 direct PTT keys
//    16-bit word = [port1 (P17..P10)] [port0 (P07..P00)]
//    Rows  0..3 : P00..P03  (word bits 0..3)   driven LOW one at a time
//    PTT A      : P04       (word bit 4)       straight to GND, active LOW
//    PTT B      : P05       (word bit 5)       straight to GND, active LOW
//    Cols  0..5 : P10..P15  (word bits 8..13)  inputs with pull-up, active LOW
//    key bit = row * 6 + col  (0..21). Matrix slots 22/23 are unused.
// ---------------------------------------------------------------------
constexpr uint8_t  PCF8575_ADDR        = 0x20;
constexpr uint8_t  KEYPAD_BITS         = 24;
constexpr uint8_t  KEYPAD_ROWS         = 4;
constexpr uint8_t  KEYPAD_COLS         = 6;
constexpr uint16_t PCF_PTT_A_PIN       = 1u << 4;
constexpr uint16_t PCF_PTT_B_PIN       = 1u << 5;
constexpr uint8_t  PCF_COL_SHIFT       = 8;
constexpr uint16_t PCF_COL_MASK        = 0x3F00;
constexpr uint32_t KEYPAD_I2C_RETRY_MS = 1000;   // probe interval while the chip is missing
constexpr uint8_t  KEYPAD_I2C_FAIL_LIMIT = 3;    // consecutive failures before "offline"

// ---------------------------------------------------------------------
//  GPS (UART2, receive only)
// ---------------------------------------------------------------------
constexpr int8_t   PIN_GPS_RX    = 16;
constexpr int8_t   PIN_GPS_TX    = -1;           // not connected
constexpr uint32_t GPS_BAUD      = 9600;

// ---------------------------------------------------------------------
//  Time (India Standard Time, UTC+05:30)
// ---------------------------------------------------------------------
constexpr const char* TZ_POSIX      = "IST-5:30";    // POSIX sign is inverted
constexpr int32_t     TZ_OFFSET_SEC = 19800;
#define TZ_OFFSET_STR "+05:30"
constexpr const char* NTP_SERVER_1  = "pool.ntp.org";
constexpr const char* NTP_SERVER_2  = "time.google.com";
constexpr const char* NTP_SERVER_3  = "time.cloudflare.com";
constexpr uint32_t    TIME_GPS_RESYNC_MS = 3600000UL;          // refresh a GPS-set clock hourly
constexpr uint32_t    TIME_NTP_STALE_MS  = 12UL * 3600000UL;   // offline: let GPS refresh an old NTP time

// ---------------------------------------------------------------------
//  GPS timeline logger
// ---------------------------------------------------------------------
#define TRACK_DIR "/tracks"
constexpr uint8_t  TRACK_BUF_POINTS    = 16;         // RAM buffer (16 bytes each = 256 B)
constexpr uint8_t  TRACK_FLUSH_AT      = 12;         // flush when this many are waiting
constexpr uint32_t TRACK_FLUSH_IDLE_MS = 120000UL;   // ...or when the oldest has waited this long
constexpr float    TRACK_MIN_MOVE_M    = 3.0f;       // skip points closer than this to the last one

// ---------------------------------------------------------------------
//  Wi-Fi / web mirror / App Store: only used when BASEOS_DEV_WEBMIRROR == 1 (Lite) and by SyncApp
// ---------------------------------------------------------------------
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 15000;

// Seeded into NVS ONCE (first boot / after Factory Reset) so the device can join a phone hotspot.
#define WIFI_DEFAULT_SSID "APK"
#define WIFI_DEFAULT_PASS "apkaran03"

constexpr uint16_t WEB_PORT           = 80;
constexpr uint32_t WEB_FRAME_BYTES    = (uint32_t)TFT_W * TFT_H * 2;   // 115200, RGB565
constexpr uint32_t WEB_IDLE_SLEEP_MS  = 20000;     // Wi-Fi modem sleep returns after this long without a request
static_assert(WEB_FRAME_BYTES == 115200, "web mirror frame size");

#define APP_STORE_MANIFEST_URL "https://raw.githubusercontent.com/prabhaflutes/BaseOS-apps/main/apps.json"
constexpr uint8_t  APP_STORE_MAX_APPS        = 32;
constexpr uint32_t APP_STORE_HTTP_TIMEOUT_MS = 8000;
constexpr uint32_t APP_STORE_REFRESH_MS      = 600000UL;    // re-fetch the list after 10 minutes

// ---------------------------------------------------------------------
//  Instant App Runtime (.bapp): zero-reboot installable apps
// ---------------------------------------------------------------------
constexpr uint32_t BAPP_MAX_BYTES = 16384UL;      // 16 KB max instant app size

// ---------------------------------------------------------------------
//  Built-in Online + Offline Map (ArcGIS JPEG tiles cached to SD as .565)
// ---------------------------------------------------------------------
#define MAP_CACHE_DIR "/maps"
constexpr double   MAP_DEFAULT_LAT     = 25.5941;    // Patna, Bihar (used before first GPS fix)
constexpr double   MAP_DEFAULT_LON     = 85.1376;
constexpr uint8_t  MAP_DEFAULT_ZOOM    = 13;
constexpr uint8_t  MAP_MIN_ZOOM        = 3;
constexpr uint8_t  MAP_MAX_ZOOM        = 17;
constexpr uint32_t MAP_HTTP_TIMEOUT_MS = 7000;

// ---------------------------------------------------------------------
//  Battery
// ---------------------------------------------------------------------
constexpr int8_t   PIN_BAT_ADC        = 35;     // ADC1_CH7, safe with Wi-Fi
constexpr uint32_t BAT_DIV_MULT       = 2;      // 2x100k divider
constexpr int16_t  BAT_TRIM_MV        = 0;      // calibration offset (battery side)
constexpr uint8_t  BAT_SAMPLES        = 16;
constexpr uint16_t BAT_PRESENT_MIN_MV = 2500;   // below this: no battery / USB only

// ---------------------------------------------------------------------
//  Key bit map (unchanged)
// ---------------------------------------------------------------------
constexpr uint32_t KBIT(uint8_t i) { return 1UL << i; }

constexpr uint8_t KB_UP = 0, KB_DOWN = 1, KB_LEFT = 2, KB_RIGHT = 3;
constexpr uint8_t KB_SELECT = 4, KB_BACK = 5, KB_MENU = 6, KB_HOME = 7;
constexpr uint8_t KB_T9_FIRST = 8;     // bits 8..15 = T9 1..8
constexpr uint8_t KB_T9_9 = 16, KB_STAR = 17, KB_0 = 18, KB_HASH = 19;
constexpr uint8_t KB_ACTION = 20, KB_AUX1 = 21, KB_AUX2 = 22, KB_AUX3 = 23;
constexpr uint8_t KB_PTT_A = KB_AUX2, KB_PTT_B = KB_AUX3;   // direct thumb switches

constexpr uint32_t KEY_UP     = KBIT(KB_UP);
constexpr uint32_t KEY_DOWN   = KBIT(KB_DOWN);
constexpr uint32_t KEY_LEFT   = KBIT(KB_LEFT);
constexpr uint32_t KEY_RIGHT  = KBIT(KB_RIGHT);
constexpr uint32_t KEY_SELECT = KBIT(KB_SELECT);
constexpr uint32_t KEY_BACK   = KBIT(KB_BACK);
constexpr uint32_t KEY_MENU   = KBIT(KB_MENU);
constexpr uint32_t KEY_HOME   = KBIT(KB_HOME);

constexpr uint32_t KEY_T9_1   = KBIT(8);
constexpr uint32_t KEY_T9_2   = KBIT(9);
constexpr uint32_t KEY_T9_3   = KBIT(10);
constexpr uint32_t KEY_T9_4   = KBIT(11);
constexpr uint32_t KEY_T9_5   = KBIT(12);
constexpr uint32_t KEY_T9_6   = KBIT(13);
constexpr uint32_t KEY_T9_7   = KBIT(14);
constexpr uint32_t KEY_T9_8   = KBIT(15);
constexpr uint32_t KEY_T9_9   = KBIT(KB_T9_9);
constexpr uint32_t KEY_STAR   = KBIT(KB_STAR);
constexpr uint32_t KEY_0      = KBIT(KB_0);
constexpr uint32_t KEY_HASH   = KBIT(KB_HASH);

constexpr uint32_t KEY_ACTION = KBIT(KB_ACTION);   // green call-style key: quick confirm
constexpr uint32_t KEY_AUX1   = KBIT(KB_AUX1);
constexpr uint32_t KEY_AUX2   = KBIT(KB_AUX2);
constexpr uint32_t KEY_AUX3   = KBIT(KB_AUX3);
constexpr uint32_t KEY_PTT_A  = KEY_AUX2;
constexpr uint32_t KEY_PTT_B  = KEY_AUX3;

constexpr uint32_t KEY_NAV_MASK    = 0x00000FUL;   // bits 0..3
constexpr uint32_t KEY_T9_MASK     = 0x0FFF00UL;   // bits 8..19 (1-9, *, 0, #)
constexpr uint32_t KEY_AUX_MASK    = 0xE00000UL;   // bits 21..23 (spare / PTT)
constexpr uint32_t KEY_MATRIX_MASK = 0x3FFFFFUL;   // bits 0..21 come from the matrix
constexpr uint32_t KEY_PTT_MASK    = KEY_PTT_A | KEY_PTT_B;
constexpr uint32_t KEY_ALL_MASK    = 0xFFFFFFUL;
constexpr uint32_t KEY_REPEAT_MASK = KEY_NAV_MASK; // auto-repeat arrows only

// ---------------------------------------------------------------------
//  Input timing
// ---------------------------------------------------------------------
constexpr uint32_t KEYPAD_SCAN_MS           = 5;    // a full matrix scan is ~0.9 ms of I2C
constexpr uint32_t KEYPAD_DEBOUNCE_MS       = 14;
constexpr uint32_t KEYPAD_LONG_PRESS_MS     = 500;
constexpr uint32_t KEYPAD_REPEAT_DELAY_MS   = 400;
constexpr uint32_t KEYPAD_REPEAT_RATE_MS    = 120;
constexpr uint8_t  KEYPAD_MAX_SIMULTANEOUS  = 8;   // more than this = bad frame, ignored

constexpr uint32_t T9_TAP_TIMEOUT_MS = 900;
constexpr uint8_t  T9_MAX_LEN        = 64;         // buffer size incl. NUL (63 chars = WPA2 max)

// Serial fallback timing (tap = press length, gap = release length)
constexpr uint32_t SERIAL_TAP_MS  = 24;
constexpr uint32_t SERIAL_GAP_MS  = 12;
constexpr uint32_t SERIAL_HOLD_MS = 750;

constexpr uint32_t STATS_PERIOD_MS = 1000;

// ---------------------------------------------------------------------
//  Display / lock / apps
// ---------------------------------------------------------------------
// TFT backlight pin. -1 = BLK wired to 3.3 V (breadboard): brightness cannot change, the screen
// timeout only blanks the panel. Set a free GPIO on the PCB and the backlight is PWM-dimmed.
constexpr int8_t   PIN_TFT_BLK           = -1;
constexpr uint32_t LOCK_CHORD_WINDOW_MS  = 1000;  // MENU, then * within this time
constexpr uint32_t LOCK_SLEEP_MS         = 10000; // locked screen blanks after this
constexpr uint32_t APP_MAX_BYTES         = 1966080UL;   // ota partition size
constexpr uint8_t  NOTIF_MAX             = 20;     // RAM inbox
constexpr uint32_t NOTIF_TOAST_MS        = 3000;
constexpr uint8_t  BAT_LOW_PCT           = 15;

// ---------------------------------------------------------------------
//  UI palette (RGB565): deep-slate theme, soft cards, blue accent
// ---------------------------------------------------------------------
constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

namespace Theme {
extern uint16_t BG;
extern uint16_t BAR;
extern uint16_t SURFACE;
extern uint16_t SURFACE_HI;
extern uint16_t BORDER;
extern uint16_t SHINE;
extern uint16_t TEXT;
extern uint16_t TEXT_DIM;
extern uint16_t ACCENT;
extern uint16_t SEL;
extern uint16_t ACCENT_DIM;
extern uint16_t ON_ACCENT;
extern uint16_t OK;
extern uint16_t OK_TEXT;
extern uint16_t WARN;
extern uint16_t ERR;
extern uint16_t VIOLET;
extern uint16_t TEAL;
extern uint16_t PINK;
extern uint16_t SKY;
extern uint16_t HILL1;
extern uint16_t HILL2;
extern uint16_t DOCK_TRAY;
extern uint16_t WEATHER_CARD;
extern uint16_t WEATHER_TILE;
extern uint16_t DATE_SKY;

constexpr uint8_t COUNT = 2;   // 0 = Light, 1 = Dark
void        apply(uint8_t idx);
uint8_t     current();
bool        isDark();
const char* name(uint8_t idx);
uint16_t    appColorByHash(const char* appId);
}  // namespace Theme
