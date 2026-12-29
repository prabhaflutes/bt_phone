#include "display_strip.h"

typedef uint32_t __attribute__((may_alias)) u32_alias;

// Fast fill of n RGB565 pixels, writing 32 bits at a time when aligned.
static inline void fillSpan(uint16_t* p, int32_t n, uint16_t c) {
  if (n <= 0) return;
  if (reinterpret_cast<uintptr_t>(p) & 2) {   // 2-byte aligned only: write one pixel first
    *p++ = c;
    --n;
  }
  const uint32_t v = ((uint32_t)c << 16) | c;
  u32_alias* q = reinterpret_cast<u32_alias*>(p);
  for (int32_t i = n >> 1; i > 0; --i) *q++ = v;
  if (n & 1) *reinterpret_cast<uint16_t*>(q) = c;
}

// ---------------------------------------------------------------------
//  StripCanvas
// ---------------------------------------------------------------------
StripCanvas::StripCanvas() : Adafruit_GFX(TFT_W, TFT_H), _y0(0) {
  memset(_buf, 0, sizeof(_buf));
}

void StripCanvas::setStrip(uint8_t index) {
  _y0 = (int16_t)index * STRIP_H;
}

bool StripCanvas::intersects(int16_t y, int16_t h) const {
  return (y < _y0 + STRIP_H) && (y + h > _y0);
}

void StripCanvas::drawPixel(int16_t x, int16_t y, uint16_t color) {
  y -= _y0;
  if ((uint16_t)x >= TFT_W || (uint16_t)y >= STRIP_H) return;   // negative wraps to huge
  _buf[(int32_t)y * TFT_W + x] = color;
}

void StripCanvas::fillScreen(uint16_t color) {
  fillSpan(_buf, (int32_t)TFT_W * STRIP_H, color);
}

void StripCanvas::fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) {
  if (w <= 0 || h <= 0) return;
  int32_t x0 = x < 0 ? 0 : x;
  int32_t x1 = (int32_t)x + w;
  if (x1 > TFT_W) x1 = TFT_W;
  int32_t ya = (int32_t)y - _y0;
  int32_t yb = ya + h;
  if (ya < 0) ya = 0;
  if (yb > STRIP_H) yb = STRIP_H;
  if (x1 <= x0 || yb <= ya) return;
  for (int32_t row = ya; row < yb; row++) {
    fillSpan(&_buf[row * TFT_W + x0], x1 - x0, color);
  }
}

void StripCanvas::drawFastHLine(int16_t x, int16_t y, int16_t w, uint16_t color) {
  fillRect(x, y, w, 1, color);
}

void StripCanvas::drawFastVLine(int16_t x, int16_t y, int16_t h, uint16_t color) {
  fillRect(x, y, 1, h, color);
}

// ---------------------------------------------------------------------
//  DisplayStrip
// ---------------------------------------------------------------------
DisplayStrip::DisplayStrip()
    : _spi(HSPI), _tft(&_spi, PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST), _lastFrameUs(0), _hashValid(false) {
  memset(_cell, 0, sizeof(_cell));
}

void DisplayStrip::begin() {
  pinMode(PIN_TFT_CS, OUTPUT);
  digitalWrite(PIN_TFT_CS, HIGH);

  // Start HSPI ourselves first so the library's own begin() is a no-op and
  // GPIO12 (strapping pin) is never claimed as MISO.
  _spi.begin(PIN_TFT_SCK, PIN_TFT_MISO, PIN_TFT_MOSI, -1);

  _tft.init(TFT_W, TFT_H, TFT_SPI_MODE);
  _tft.setSPISpeed(TFT_SPI_HZ);
  _tft.setRotation(TFT_ROTATION);

  _canvas.setTextWrap(false);
  clear(Theme::BG);
}

// ---------------------------------------------------------------------
//  Cell-level dirty tracking.  Every strip is drawn into the 3.8 KB buffer, then cut into ten 24 x 8
//  pixel cells. A cell is hashed (about 1 us each); only cells whose hash CHANGED are sent over SPI,
//  merged into runs. Moving a highlight, flipping a toggle or ticking a clock therefore sends a few
//  hundred bytes to a few KB instead of whole 240-px bands, and the panel never "wipes".
// ---------------------------------------------------------------------
static constexpr uint8_t CELL_W = 24;
static constexpr uint8_t CELLS  = TFT_W / CELL_W;               // 10
static_assert(TFT_W % CELL_W == 0, "TFT_W must be a multiple of 24");
static_assert(CELLS <= 16, "cell mask is 16 bits");

static uint32_t hashCell(const uint16_t* strip, uint8_t cell) {
  uint32_t h = 2166136261UL;
  for (uint8_t r = 0; r < STRIP_H; r++) {
    const u32_alias* w = reinterpret_cast<const u32_alias*>(strip + (uint32_t)r * TFT_W + (uint32_t)cell * CELL_W);
    for (uint8_t i = 0; i < CELL_W / 2; i++) h = (h ^ w[i]) * 16777619UL;
  }
  return h;
}

void DisplayStrip::invalidate() { _hashValid = false; }

void DisplayStrip::flushStrip(uint8_t index) { flushSpan(index, 0, TFT_W); }

void DisplayStrip::flushSpan(uint8_t index, uint16_t x0, uint16_t w) {
  _tft.startWrite();
  _tft.setAddrWindow(x0, (uint16_t)index * STRIP_H, w, STRIP_H);
  uint16_t* b = _canvas.buffer();
  if (w == TFT_W) {
    // block = true: the DMA/FIFO must finish before the buffer is reused.
    _tft.writePixels(b, (uint32_t)TFT_W * STRIP_H, true, TFT_PIXELS_BIG_ENDIAN);
  } else {                                                      // a sub-window: one row per call, no copying
    for (uint8_t r = 0; r < STRIP_H; r++) _tft.writePixels(b + (uint32_t)r * TFT_W + x0, w, true, TFT_PIXELS_BIG_ENDIAN);
  }
  _tft.endWrite();
}

void DisplayStrip::render(DrawFn fn, void* ctx, int16_t yMin, int16_t yMax) {
  if (!fn) return;
  if (yMin < 0) yMin = 0;
  if (yMax > (int16_t)TFT_H - 1) yMax = TFT_H - 1;
  if (yMax < yMin) return;

  const uint32_t t0 = micros();
  const uint8_t s0 = yMin / STRIP_H;
  const uint8_t s1 = yMax / STRIP_H;
  for (uint8_t s = s0; s <= s1; s++) {
    _canvas.setStrip(s);
    fn(_canvas, ctx);

    const uint16_t* buf = _canvas.buffer();
    uint32_t hc[CELLS];
    uint16_t mask = 0;
    for (uint8_t k = 0; k < CELLS; k++) {
      hc[k] = hashCell(buf, k);
      if (!_hashValid || hc[k] != _cell[s][k]) mask |= (uint16_t)(1u << k);
    }
    if (!mask) continue;
    memcpy(_cell[s], hc, sizeof(hc));

    uint8_t k = 0;
    while (k < CELLS) {                                          // runs of changed cells; a single clean cell between two changed ones is bridged
      if (!(mask & (1u << k))) { k++; continue; }
      const uint8_t first = k;
      uint8_t last = k;
      while (k < CELLS) {
        if (mask & (1u << k)) { last = k; k++; }
        else if (k + 1 < CELLS && (mask & (1u << (k + 1)))) k++;
        else break;
      }
      flushSpan(s, (uint16_t)first * CELL_W, (uint16_t)(last - first + 1) * CELL_W);
      k = (uint8_t)(last + 1);
    }
  }
  _hashValid = _hashValid || (s0 == 0 && s1 == STRIP_COUNT - 1);   // hashes are trustworthy once a full frame went out
  _lastFrameUs = micros() - t0;
}

void DisplayStrip::clear(uint16_t color) {
  _canvas.fillScreen(color);
  for (uint8_t s = 0; s < STRIP_COUNT; s++) flushStrip(s);
  _hashValid = false;                      // the panel now shows a flat colour: resend everything next frame
}

const uint16_t* DisplayStrip::renderStrip(uint8_t index, DrawFn fn, void* ctx) {
  if (index >= STRIP_COUNT) index = STRIP_COUNT - 1;
  _canvas.setStrip(index);
  if (fn) fn(_canvas, ctx);
  return _canvas.buffer();
}
