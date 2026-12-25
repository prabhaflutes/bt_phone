#pragma once
// =====================================================================
//  BaseOS Unified v4.0 - hfp_audio.h
//  Always-On Integrated Bluetooth Classic HFP + <50 ms Full-Duplex I2S
//  * Runs 24/7 on Core 0 regardless of which BaseOS screen/app is open
//  * Tiny bounded rings (360 B CVSD / 720 B mSBC) with drop-oldest policy
//  * Pop-free Earpiece <-> Speaker switching + half-duplex echo trim
//  * Live 4 Hz Mic-Active meter + Local <35 ms Loopback Test
// =====================================================================
#include <Arduino.h>
#include <stdint.h>
#include <stdbool.h>

enum AudioOutput : uint8_t { AUDIO_OUT_EARPIECE = 0, AUDIO_OUT_SPEAKER = 1, AUDIO_OUT_PHONE = 2 };
enum CallState   : uint8_t { CALL_IDLE = 0, CALL_INCOMING, CALL_OUTGOING, CALL_ACTIVE };

struct HfpState {
  bool        bt_connected;
  bool        audio_connected;
  bool        wideband_msbc;      // true = 16 kHz HD, false = 8 kHz CVSD
  bool        pairing_mode;
  char        ssp_code[8];
  char        phone_name[24];
  int         phone_signal;       // 0..5
  int         phone_battery;      // 0..5
  CallState   call_state;
  char        caller_num[28];
  uint32_t    call_start_ms;
  AudioOutput output;
  bool        mic_muted;
  uint8_t     volume;             // 0..15 (HFP +VGS)
  uint8_t     mic_level;          // 0..3 live mic-active bars
  bool        loopback_active;
  uint32_t    underruns;
  uint32_t    overruns;
};

void            hfp_init();
const HfpState& hfp_state();

void hfp_dial(const char* number);
void hfp_redial();
void hfp_answer();
void hfp_hangup();
void hfp_send_dtmf(char ch);
void hfp_set_volume(uint8_t vol0_15);
void hfp_set_mute(bool muted);
void hfp_set_output(AudioOutput out);
void hfp_start_pairing();
void hfp_set_loopback(bool on);
void hfp_play_test_tone(AudioOutput target);
