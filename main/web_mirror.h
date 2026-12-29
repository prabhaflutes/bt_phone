#pragma once
#include <Arduino.h>
#include "baseos_config.h"
#include "display_strip.h"
#include "keypad_165.h"
void web_begin(DisplayStrip& display, Keypad165& keypad, DrawFn draw);
void web_update(uint32_t now);
void web_frameChanged();
bool web_running();
bool web_clientConnected();
const char* web_url();
bool web_isStreamingMirror();
