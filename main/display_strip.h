#pragma once
// =====================================================================
//  BaseOS - display_strip.h
//  240x15 RGB565 strip canvas (7200 bytes, static) rendered 16 times per
//  frame and flushed to the ST7789 over HSPI. No framebuffer.
//
//  Drawing model: the draw callback is invoked once per strip. It must
//  draw the WHOLE screen (using absolute 0..239 coordinates) every time;
//  pixels outside the current strip are clipped for free. Start the
//  callback with canvas.fillScreen(bg). Use canvas.intersects(y, h) to
//  skip widgets that are not in the current strip.
// =====================================================================
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <SPI.h>
#include "baseos_config.h"

class StripCanvas : public Adafruit_GFX {
 public:
  StripCanvas();

  void     setStrip(uint8_t index);                 // 0..STRIP_COUNT-1
  int16_t  stripTop() const { return _y0; }
  bool     intersects(int16_t y, int16_t h) const;  // does [y, y+h) touch this strip?
  uint16_t* buffer() { return _buf; }

  void drawPixel(int16_t x, int16_t y, uint16_t color) override;
  void fillScreen(uint16_t color) override;
  void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) override;
  void drawFastHLine(int16_t x, int16_t y, int16_t w, uint16_t color) override;
  void drawFastVLine(int16_t x, int16_t y, int16_t h, uint16_t color) override;

 private:
  alignas(4) uint16_t _buf[TFT_W * STRIP_H];
  int16_t _y0;
};

typedef void (*DrawFn)(StripCanvas& canvas, void* ctx);

class DisplayStrip {
 public:
  DisplayStrip();

  void begin();

  // Run `fn` for every strip that overlaps [yMin, yMax] and flush each one.
  void render(DrawFn fn, void* ctx = nullptr, int16_t yMin = 0, int16_t yMax = TFT_H - 1);

  // Forget what the panel currently shows: the next render() sends every strip again.
  void invalidate();

  // Fill the whole panel with one color (no callback).
  void clear(uint16_t color);

  // Render ONE strip into the shared canvas WITHOUT touching the panel and return its
  // 240x15 RGB565 buffer (native byte order). Valid until the next render()/renderStrip().
  // Used by the web mirror to stream a frame with no extra framebuffer.
  const uint16_t* renderStrip(uint8_t index, DrawFn fn, void* ctx);

  StripCanvas&     canvas() { return _canvas; }
  Adafruit_ST7789& tft()    { return _tft; }
  uint32_t         lastFrameUs() const { return _lastFrameUs; }

 private:
  void flushStrip(uint8_t index);
  void flushSpan(uint8_t index, uint16_t x0, uint16_t w);   // x0 / w in pixels, a run of 24-px cells

  SPIClass        _spi;
  Adafruit_ST7789 _tft;
  StripCanvas     _canvas;
  uint32_t        _lastFrameUs;
  uint32_t        _cell[STRIP_COUNT][TFT_W / 24];   // hash of every 24x8 cell last sent to the panel (1200 bytes)
  bool            _hashValid;            // false -> send everything on the next render()
};
