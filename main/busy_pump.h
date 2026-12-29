#pragma once
// =====================================================================
//  BaseOS - busy_pump.h
//  Downloads and flashing are blocking operations. While they run they
//  call busy_pump() often; the router installs a function that
//    * keeps the GPS UART drained,
//    * scans the keypad,
//    * redraws the progress screen (rate limited),
//    * and returns true when the user pressed BACK (cancel).
// =====================================================================
#include <Arduino.h>

typedef bool (*BusyPumpFn)(bool force);

inline BusyPumpFn& busy_fn() {
  static BusyPumpFn fn = nullptr;
  return fn;
}

inline void busy_setPump(BusyPumpFn fn) { busy_fn() = fn; }

// force = redraw now even if the last redraw was recent.
// Returns true if the user asked to cancel.
inline bool busy_pump(bool force = false) {
  BusyPumpFn fn = busy_fn();
  return fn ? fn(force) : false;
}
