#include "keypad_165.h"
#include <Wire.h>
#include <ctype.h>

// =====================================================================
//  T9 engine
// =====================================================================
// Index = digit key. Digits sit at the end of each set, so the full cycle
// is letters then the digit. Stored in flash (const), no RAM cost.
static const char* const T9_SETS[10] = {
    " 0",          // 0
    ".,?!'-_@1",   // 1
    "abc2",        // 2
    "def3",        // 3
    "ghi4",        // 4
    "jkl5",        // 5
    "mno6",        // 6
    "pqrs7",       // 7
    "tuv8",        // 8
    "wxyz9"        // 9
};
static const char T9_SYMBOLS[] = "#$%&*()+=/:;<>~^|[]{}\\\"`";   // '#' key

// slot: 0..8 = keys 1..9, 9 = '*', 10 = '0', 11 = '#'
static inline const char* slotSet(uint8_t slot) {
  if (slot <= 8) return T9_SETS[slot + 1];
  if (slot == 10) return T9_SETS[0];
  return T9_SYMBOLS;   // slot 11
}

void T9Engine::begin(char* buf, uint8_t capacity) {
  _buf = buf;
  _cap = capacity;
  _pending = false;
  if (!_buf || _cap == 0) { _len = 0; return; }
  _buf[_cap - 1] = '\0';
  _len = (uint8_t)strlen(_buf);
}

void T9Engine::clear() {
  _pending = false;
  _len = 0;
  if (_buf && _cap) _buf[0] = '\0';
}

void T9Engine::setText(const char* s) {
  if (!_buf || _cap == 0) return;
  _pending = false;
  strncpy(_buf, s ? s : "", _cap - 1);
  _buf[_cap - 1] = '\0';
  _len = (uint8_t)strlen(_buf);
}

const char* T9Engine::modeLabel() const {
  switch (_mode) {
    case T9_LOWER: return "abc";
    case T9_UPPER: return "ABC";
    default:       return "123";
  }
}

void T9Engine::setMode(T9Mode m) {
  _pending = false;   // commit
  _mode = m;
}

void T9Engine::cycleMode() {
  setMode((T9Mode)((_mode + 1) % 3));
}

char T9Engine::glyph(char c) const {
  if (_mode == T9_UPPER && isalpha((unsigned char)c)) return (char)toupper((unsigned char)c);
  return c;
}

bool T9Engine::append(char c) {
  if (!_buf || _len >= _cap - 1) return false;
  _buf[_len++] = c;
  _buf[_len] = '\0';
  return true;
}

bool T9Engine::backspace() {
  _pending = false;
  if (!_buf || _len == 0) return false;
  _buf[--_len] = '\0';
  return true;
}

bool T9Engine::tick(uint32_t now) {
  if (_pending && (uint32_t)(now - _lastTap) >= T9_TAP_TIMEOUT_MS) {
    _pending = false;
    return true;   // pending highlight changed
  }
  return false;
}

bool T9Engine::tap(uint8_t slot, uint32_t now) {
  if (slot == 9) {            // '*' = cycle mode
    cycleMode();
    return true;
  }

  if (_mode == T9_NUMERIC) {
    _pending = false;
    char c = (slot <= 8) ? (char)('1' + slot) : (slot == 10 ? '0' : '#');
    return append(c);
  }

  const char* set = slotSet(slot);
  const uint8_t n = (uint8_t)strlen(set);

  // Same key again within the timeout: cycle the pending character in place.
  if (_pending && _pendSlot == slot && _len > 0) {
    _pendIdx = (uint8_t)((_pendIdx + 1) % n);
    _buf[_len - 1] = glyph(set[_pendIdx]);
    _lastTap = now;
    return true;
  }

  // Different key (or timed out): commit and start a new character.
  _pending = false;
  if (!append(glyph(set[0]))) return false;   // buffer full
  _pending = true;
  _pendSlot = slot;
  _pendIdx = 0;
  _lastTap = now;
  return true;
}

// Long-press on a digit key turns the pending letter into the digit.
bool T9Engine::longDigit(uint8_t slot) {
  if (_mode == T9_NUMERIC) return false;
  if (slot == 9 || slot == 11) return false;
  if (!_pending || _pendSlot != slot || _len == 0) return false;
  _buf[_len - 1] = (slot <= 8) ? (char)('1' + slot) : '0';
  _pending = false;
  return true;
}

bool T9Engine::process(uint32_t pressed, uint32_t longPressed, uint32_t now) {
  if (!_buf) return false;
  bool changed = tick(now);

  if (longPressed & KEY_BACK) {         // hold BACK = clear all
    clear();
    changed = true;
  }

  uint32_t l = longPressed & KEY_T9_MASK;
  while (l) {
    uint8_t bit = (uint8_t)__builtin_ctz(l);
    l &= l - 1;
    changed |= longDigit(bit - KB_T9_FIRST);
  }

  if (pressed & KEY_BACK) changed |= backspace();

  uint32_t p = pressed & KEY_T9_MASK;
  while (p) {
    uint8_t bit = (uint8_t)__builtin_ctz(p);
    p &= p - 1;
    changed |= tap(bit - KB_T9_FIRST, now);
  }
  return changed;
}

// =====================================================================
//  Keypad
// =====================================================================
static const char* const KEY_NAMES[KEYPAD_BITS] = {
    "UP", "DOWN", "LEFT", "RIGHT", "SEL", "BACK", "MENU", "HOME",
    "1", "2", "3", "4", "5", "6", "7", "8",
    "9", "*", "0", "#", "ACT", "AUX1", "PTT-A", "PTT-B"};

const char* Keypad165::keyName(uint8_t bit) {
  return bit < KEYPAD_BITS ? KEY_NAMES[bit] : "?";
}

void Keypad165::maskToNames(uint32_t mask, char* out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  size_t used = 0;
  for (uint8_t i = 0; i < KEYPAD_BITS; i++) {
    if (!(mask & KBIT(i))) continue;
    const char* nm = KEY_NAMES[i];
    size_t need = strlen(nm) + (used ? 1 : 0);
    if (used + need + 1 > cap) break;
    if (used) out[used++] = ' ';
    strcpy(out + used, nm);
    used += strlen(nm);
  }
}

// ---------------------------------------------------------------------
//  I2C helpers (PCF8575: write = 2 bytes [P07..P00][P17..P10], read = same)
//  A pin written 1 is a weak pull-up (input); written 0 it sinks hard.
// ---------------------------------------------------------------------
// If a slave was reset mid-transfer it can hold SDA low forever. Clock SCL up
// to 9 times and finish with a STOP so Wire starts on a clean bus.
static void i2cRecoverBus() {
  pinMode(PIN_I2C_SDA, INPUT_PULLUP);
  pinMode(PIN_I2C_SCL, OUTPUT);
  digitalWrite(PIN_I2C_SCL, HIGH);
  delayMicroseconds(5);
  for (uint8_t i = 0; i < 9 && digitalRead(PIN_I2C_SDA) == LOW; i++) {
    digitalWrite(PIN_I2C_SCL, LOW);
    delayMicroseconds(5);
    digitalWrite(PIN_I2C_SCL, HIGH);
    delayMicroseconds(5);
  }
  pinMode(PIN_I2C_SDA, OUTPUT);       // STOP: SDA rises while SCL is high
  digitalWrite(PIN_I2C_SDA, LOW);
  delayMicroseconds(5);
  digitalWrite(PIN_I2C_SCL, HIGH);
  delayMicroseconds(5);
  digitalWrite(PIN_I2C_SDA, HIGH);
  delayMicroseconds(5);
}

bool Keypad165::pcfWrite(uint16_t word) {
  Wire.beginTransmission(PCF8575_ADDR);
  Wire.write((uint8_t)(word & 0xFF));         // port 0
  Wire.write((uint8_t)(word >> 8));           // port 1
  return Wire.endTransmission() == 0;
}

bool Keypad165::pcfRead(uint16_t& word) {
  if (Wire.requestFrom((int)PCF8575_ADDR, 2) != 2) return false;
  const uint8_t lo = (uint8_t)Wire.read();
  const uint8_t hi = (uint8_t)Wire.read();
  word = (uint16_t)(lo | ((uint16_t)hi << 8));
  return true;
}

static void keypadTask(void* arg);        // defined below, started by begin()

void Keypad165::begin(bool hardware) {
  _hw = hardware;
  _i2cOk = false;
  _i2cFail = 0;
  _i2cRetryAt = 0;
  _lastGood = 0;

  // The shared I2C bus is brought up even when the keypad hardware is disabled, so
  // later sensors (compass, barometer, IMU) always find a working Wire.
  i2cRecoverBus();
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, I2C_HZ);
  Wire.setTimeOut(I2C_TIMEOUT_MS);
  if (_hw) _i2cOk = pcfWrite(0xFFFF);         // all high = idle; also probes the chip

  _stable = 0;
  _evPress = _evRelease = _evLong = _evRepeat = 0;
  _lastMirror = _pMirror;
  _pPress = 0;
  _pRelease = 0;
  _pLong = 0;
  _pRepeat = 0;
  _pMirror = false;
  _longDone = _chgMask = 0;
  memset(_chgAt, 0, sizeof(_chgAt));
  memset(_downAt, 0, sizeof(_downAt));
  memset(_nextRep, 0, sizeof(_nextRep));
  _lastScan = 0;
  _sqHead = _sqTail = 0;
  _vqHead = 0;
  _vqTail = 0;
  _injMask = 0;
  _injUntil = _injGapUntil = 0;

  // Background scanner: runs on the same core as loop() with a higher priority; it sleeps between scans
  // (the I2C transfers wait on the hardware), so it costs almost no CPU.
  if (!_task) {
    if (xTaskCreatePinnedToCore(keypadTask, "keys", 3072, this, 4, &_task, 1) != pdPASS) _task = nullptr;
  }
}

// Scan the 4x6 matrix (one row LOW at a time) and the 2 direct PTT pins.
// Returns the 24-bit pressed mask (1 = pressed). Never hangs: a missing chip
// returns 0 and is only re-probed every KEYPAD_I2C_RETRY_MS.
uint32_t Keypad165::readMatrix(uint32_t now) {
  if (!_i2cOk) {
    if ((int32_t)(now - _i2cRetryAt) < 0) return 0;        // backing off
    if (!pcfWrite(0xFFFF)) {
      _i2cRetryAt = now + KEYPAD_I2C_RETRY_MS;
      return 0;
    }
    _i2cOk = true;
    _i2cFail = 0;
  }

  uint32_t keys = 0;
  uint32_t ptt = 0;
  bool ok = true;

  for (uint8_t r = 0; r < KEYPAD_ROWS; r++) {
    uint16_t w = 0;
    const uint16_t out = (uint16_t)(0xFFFF & ~(1u << r));  // this row LOW, everything else HIGH
    if (!pcfWrite(out) || !pcfRead(w)) { ok = false; break; }

    if (!(w & PCF_PTT_A_PIN)) ptt |= KEY_PTT_A;            // PTT lines are never part of the matrix
    if (!(w & PCF_PTT_B_PIN)) ptt |= KEY_PTT_B;

    const uint8_t cols = (uint8_t)(((uint16_t)~w >> PCF_COL_SHIFT) & 0x3F);   // 1 = column pulled low
    keys |= (uint32_t)cols << (r * KEYPAD_COLS);
  }
  if (ok) ok = pcfWrite(0xFFFF);                           // release all rows

  if (!ok) {
    if (++_i2cFail >= KEYPAD_I2C_FAIL_LIMIT) {             // really gone
      _i2cOk = false;
      _i2cRetryAt = now + KEYPAD_I2C_RETRY_MS;
      _lastGood = 0;
      return 0;
    }
    return _lastGood;                                      // transient blip: hold the last state
  }

  _i2cFail = 0;
  _lastGood = (keys & KEY_MATRIX_MASK) | ptt;              // matrix slots 22/23 are not populated
  return _lastGood;
}

// ---------------------------------------------------------------------
//  Serial fallback: type keys into the Serial Monitor.
//    1-9 0 * #   T9 keys          w a s d   up/left/down/right
//    e select    b back           m menu    h home
//    k action    i o p     AUX1, PTT-A, PTT-B
//  UPPERCASE letter = hold that key for ~750 ms (long press).
// ---------------------------------------------------------------------
static uint32_t mapSerialChar(char ch, bool& hold) {
  hold = (ch >= 'A' && ch <= 'Z');
  char c = hold ? (char)(ch + 32) : ch;
  switch (c) {
    case 'w': return KEY_UP;
    case 's': return KEY_DOWN;
    case 'a': return KEY_LEFT;
    case 'd': return KEY_RIGHT;
    case 'e': return KEY_SELECT;
    case 'b': return KEY_BACK;
    case 'm': return KEY_MENU;
    case 'h': return KEY_HOME;
    case 'k': return KEY_ACTION;
    case 'i': return KEY_AUX1;
    case 'o': return KEY_AUX2;
    case 'p': return KEY_AUX3;
    case '1': case '2': case '3': case '4':
    case '5': case '6': case '7': case '8':
      return KBIT((uint8_t)(KB_T9_FIRST + (c - '1')));
    case '9': return KEY_T9_9;
    case '*': return KEY_STAR;
    case '0': return KEY_0;
    case '#': return KEY_HASH;
    default:  return 0;
  }
}

uint32_t Keypad165::serialPoll(uint32_t now) {
  if (_serial) {
    while (Serial.available()) {
      int ch = Serial.read();
      if (ch < 0) break;
      uint8_t next = (uint8_t)((_sqTail + 1) & 15);
      if (next != _sqHead) {            // drop when full
        _sq[_sqTail] = (uint8_t)ch;
        _sqTail = next;
      }
    }
  }

  if (_injMask) {
    if ((int32_t)(now - _injUntil) >= 0) {
      _injMask = 0;
      _injGapUntil = now + SERIAL_GAP_MS;
    }
  } else if ((int32_t)(now - _injGapUntil) >= 0) {
    if (_vqHead != _vqTail) {           // virtual keys from the web mirror go first
      const uint8_t v = _vq[_vqHead];
      _vqHead = (uint8_t)((_vqHead + 1) & 7);
      _injMask = KBIT((uint8_t)(v & 0x1F));
      _injUntil = now + ((v & 0x80) ? SERIAL_HOLD_MS : SERIAL_TAP_MS);
    } else if (_sqHead != _sqTail) {
      char ch = (char)_sq[_sqHead];
      _sqHead = (uint8_t)((_sqHead + 1) & 15);
      bool hold = false;
      uint32_t m = mapSerialChar(ch, hold);
      if (m) {
        _injMask = m;
        _injUntil = now + (hold ? SERIAL_HOLD_MS : SERIAL_TAP_MS);
      }
    }
  }
  return _injMask;
}

bool Keypad165::injectKey(uint8_t bit, bool hold) {
  if (bit >= KEYPAD_BITS) return false;
  const uint32_t m = KBIT(bit);
  // Latch immediately so Web Mirror taps & holds fire on the very same loop() pass (< 1 ms latency)
  // with zero 45 ms tap / 25 ms gap delay and zero double-hold wait.
  portENTER_CRITICAL(&_mux);
  if (hold) _pLong  |= m;
  else      _pPress |= m;
  _pMirror = true;
  portEXIT_CRITICAL(&_mux);
  return true;
}

// ---------------------------------------------------------------------
//  update(): scan, debounce per key, generate events
// ---------------------------------------------------------------------
static void keypadTask(void* arg) {
  Keypad165* k = static_cast<Keypad165*>(arg);
  for (;;) {
    k->scanOnce();
    vTaskDelay(pdMS_TO_TICKS(KEYPAD_SCAN_MS));
  }
}

// update(): hand the loop everything the scan task latched since the previous call.
void Keypad165::update() {
  if (!_task) scanOnce();                // before begin() finished (or task creation failed): scan inline
  portENTER_CRITICAL(&_mux);
  _evPress = _pPress;
  _evRelease = _pRelease;
  _evLong = _pLong;
  _evRepeat = _pRepeat;
  _pPress = 0;
  _pRelease = 0;
  _pLong = 0;
  _pRepeat = 0;
  portEXIT_CRITICAL(&_mux);
}

void Keypad165::scanOnce() {
  const uint32_t now = millis();
  if ((uint32_t)(now - _lastScan) < KEYPAD_SCAN_MS) return;
  _lastScan = now;

  uint32_t ePress = 0, eRelease = 0, eLong = 0, eRepeat = 0;     // events produced by THIS scan

  uint32_t sample = 0;
  uint32_t phys = 0;
  if (_hw) {
    sample = readMatrix(now);
    if (__builtin_popcount(sample) > KEYPAD_MAX_SIMULTANEOUS) sample = _stable & ~_injMask;
    phys = sample;
  }
  _physStable = phys;
  sample |= serialPoll(now);            // serial + web-mirror virtual keys

  for (uint8_t i = 0; i < KEYPAD_BITS; i++) {
    const uint32_t m = KBIT(i);
    const bool s  = (sample & m) != 0;
    const bool st = (_stable & m) != 0;
    const bool isVirt = (_injMask & m) != 0;   // web / Serial key: no contact bounce, skip the 20 ms debounce

    if (s == st) {
      _chgMask &= ~m;
    } else if (!(_chgMask & m) && !(isVirt && s)) {
      _chgMask |= m;                    // change seen, start debounce timer
      _chgAt[i] = now;
    } else if ((isVirt && s) || (uint32_t)(now - _chgAt[i]) >= KEYPAD_DEBOUNCE_MS) {
      _chgMask &= ~m;
      if (s) {
        _stable |= m;
        ePress |= m;
        _downAt[i] = now;
        _nextRep[i] = now + KEYPAD_REPEAT_DELAY_MS;
        _longDone &= ~m;
      } else {
        _stable &= ~m;
        eRelease |= m;
        _longDone &= ~m;
      }
    }
  }

  // Long-press and auto-repeat for keys that are currently down.
  uint32_t h = _stable;
  while (h) {
    const uint8_t i = (uint8_t)__builtin_ctz(h);
    h &= h - 1;
    const uint32_t m = KBIT(i);
    if (!(_longDone & m) && (uint32_t)(now - _downAt[i]) >= KEYPAD_LONG_PRESS_MS) {
      _longDone |= m;
      eLong |= m;
    }
    if ((m & KEY_REPEAT_MASK) && (int32_t)(now - _nextRep[i]) >= 0) {
      eRepeat |= m;
      _nextRep[i] = now + KEYPAD_REPEAT_RATE_MS;
    }
  }

  if (ePress | eRelease | eLong | eRepeat) {
    portENTER_CRITICAL(&_mux);
    _pPress |= ePress;
    _pRelease |= eRelease;
    _pLong |= eLong;
    _pRepeat |= eRepeat;
    portEXIT_CRITICAL(&_mux);
  }
}
