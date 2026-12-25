#pragma once
// =====================================================================
//  BaseOS - keypad_165.h
//  (File and class names kept from Part 1; the hardware is now ONE
//  PCF8575 I2C expander: 4x6 matrix + 2 direct PTT keys.)
//
//  24 logical keys with per-key debounce, edge events, long-press, arrow
//  auto-repeat, Serial fallback, and a multi-tap T9 text engine.
//
//  Scanning runs in a small background task (every KEYPAD_SCAN_MS) that LATCHES key events, so a
//  tap is never lost while loop() is busy with a slow SD / flash / Wi-Fi call. Call
//  keypad.update() once per loop(): it hands over everything latched since the last call.
//  Event masks (justPressed etc.) are valid only until the next update() call.
// =====================================================================
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "baseos_config.h"

// ---------------------------------------------------------------------
//  T9 multi-tap engine (operates on a caller-owned char[] buffer)
// ---------------------------------------------------------------------
enum T9Mode : uint8_t { T9_LOWER = 0, T9_UPPER = 1, T9_NUMERIC = 2 };

class T9Engine {
 public:
  void begin(char* buf, uint8_t capacity);   // capacity includes the NUL
  void clear();
  void setText(const char* s);

  // Feed this loop's key events. Returns true if text or mode changed.
  // KEY_BACK: short press = backspace, hold = clear all. When length() == 0
  // the caller should treat a BACK press as "leave the text field".
  bool process(uint32_t pressed, uint32_t longPressed, uint32_t now);
  bool tick(uint32_t now);                   // commits a pending letter on timeout

  void        setMode(T9Mode m);
  void        cycleMode();
  T9Mode      mode() const { return _mode; }
  const char* modeLabel() const;             // "abc" / "ABC" / "123"

  const char* text() const { return _buf; }
  uint8_t     length() const { return _len; }
  uint8_t     maxLength() const { return _cap ? (uint8_t)(_cap - 1) : 0; }
  bool        hasPending() const { return _pending; }

 private:
  bool tap(uint8_t slot, uint32_t now);
  bool longDigit(uint8_t slot);
  bool append(char c);
  bool backspace();
  char glyph(char c) const;

  char*    _buf = nullptr;
  uint8_t  _cap = 0;
  uint8_t  _len = 0;
  T9Mode   _mode = T9_LOWER;
  bool     _pending = false;
  uint8_t  _pendSlot = 0;
  uint8_t  _pendIdx = 0;
  uint32_t _lastTap = 0;
};

// ---------------------------------------------------------------------
//  Keypad
// ---------------------------------------------------------------------
class Keypad165 {
 public:
  void begin(bool hardware = true);
  void enableSerialFallback(bool en) { _serial = en; }
  void update();

  uint32_t held() const         { return _stable; }
  uint32_t justPressed() const  { return _evPress; }
  uint32_t justReleased() const { return _evRelease; }
  uint32_t longPressed() const  { return _evLong; }
  uint32_t repeated() const     { return _evRepeat; }
  uint32_t pressedOrRepeated() const { return _evPress | _evRepeat; }
  bool     isHeld(uint32_t mask) const { return (_stable & mask) != 0; }

  // false while the PCF8575 is not answering on I2C (Serial fallback still works)
  bool     expanderOnline() const { return _i2cOk; }

  // Virtual key press (web mirror): taps for ~60 ms, or holds ~750 ms (long press) when
  // hold is true. Works whether or not the Serial fallback is enabled.
  // Returns false for a bad bit index or when the small queue is full.
  bool     injectKey(uint8_t bit, bool hold);
  bool     isPhysHeld(uint32_t mask) const { return (_physStable & mask) != 0; }
  bool     lastWasMirror() const { return _lastMirror; }

  static const char* keyName(uint8_t bit);
  static void maskToNames(uint32_t mask, char* out, size_t cap);

 // Internal: one scan + debounce + event pass. Called by the background task (or by update() when no
  // task is running). Not for application code.
  void     scanOnce();

 private:
  uint32_t readMatrix(uint32_t now);
  uint32_t serialPoll(uint32_t now);
  bool     pcfWrite(uint16_t word);
  bool     pcfRead(uint16_t& word);

  bool     _hw = true;
  bool     _serial = false;
  uint32_t _lastScan = 0;

  // I2C health
  bool     _i2cOk = false;
  uint8_t  _i2cFail = 0;
  uint32_t _i2cRetryAt = 0;
  uint32_t _lastGood = 0;

  volatile uint32_t _stable = 0;
  volatile uint32_t _physStable = 0;
  volatile bool _pMirror = false;
  bool _lastMirror = false;
  uint32_t _evPress = 0, _evRelease = 0, _evLong = 0, _evRepeat = 0;      // what update() handed to loop()
  volatile uint32_t _pPress = 0, _pRelease = 0, _pLong = 0, _pRepeat = 0; // latched by the scan task since then
  portMUX_TYPE _mux = portMUX_INITIALIZER_UNLOCKED;
  TaskHandle_t _task = nullptr;
  uint32_t _longDone = 0;
  uint32_t _chgMask = 0;
  uint32_t _chgAt[KEYPAD_BITS];
  uint32_t _downAt[KEYPAD_BITS];
  uint32_t _nextRep[KEYPAD_BITS];

  // Virtual keys from the web mirror (bit index, 0x80 = hold)
  uint8_t  _vq[8];
  volatile uint8_t _vqHead = 0, _vqTail = 0;   // written by loop (injectKey), read by the scan task

  // Serial fallback injection
  uint8_t  _sq[16];
  uint8_t  _sqHead = 0, _sqTail = 0;
  uint32_t _injMask = 0;
  uint32_t _injUntil = 0;
  uint32_t _injGapUntil = 0;
};
