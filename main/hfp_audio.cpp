#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <Preferences.h>
#include <SD.h>
#include "sdkconfig.h"
#include "baseos_config.h"
#include "sd_storage.h"
#include "hfp_audio.h"

#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_hf_client_api.h"
#include "esp_timer.h"
#endif

static HfpState s_st = {};
static volatile bool s_silent_mode = false;
static volatile bool s_alarm_tone  = false;
static volatile bool s_sos_siren   = false;

// Offline Voice Memo state (file I/O owned exclusively by audio_rt_task!)
enum MemoCmd : uint8_t { MEMO_CMD_NONE = 0, MEMO_CMD_REC, MEMO_CMD_PLAY, MEMO_CMD_STOP };
static volatile MemoCmd  s_memo_cmd = MEMO_CMD_NONE;
static char              s_memo_req_path[64] = "";
static volatile bool     s_memo_rec  = false;
static volatile bool     s_memo_play = false;
static volatile uint32_t s_memo_start_ms = 0;

#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_memo_mux = portMUX_INITIALIZER_UNLOCKED;

#define RING_CAP 768
struct TinyRing {
  uint8_t  buf[RING_CAP];
  volatile uint16_t head;
  volatile uint16_t tail;
  uint16_t cap;
};

static TinyRing s_rx_ring = {{0}, 0, 0, 360};
static TinyRing s_tx_ring = {{0}, 0, 0, 360};

static i2s_chan_handle_t s_tx_chan = nullptr;
static i2s_chan_handle_t s_rx_chan = nullptr;
static bool     s_i2s_active = false;
static uint32_t s_cur_rate = 8000;
static volatile uint32_t s_want_rate = 8000;
static volatile bool     s_reconfig_req = false;
static volatile bool     s_amp_ramping = false;
static volatile int8_t   s_test_tone_target = -1;
static uint32_t s_far_end_hold_ms = 0;

static volatile bool s_cind_call = false;
static volatile int  s_cind_setup = 0; // 0=idle, 1=incoming, 2=outgoing

static constexpr uint16_t MEMO_CHUNK_SAMPLES = 512;
static File     s_memo_file;
static uint32_t s_memo_data_bytes = 0;
static int16_t* s_memo_chunk = nullptr; // allocated only while recording (1 KB)
static uint16_t s_memo_chunk_pos = 0;

static uint32_t hfp_now_ms() { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

static void writeWavHeader(File& f, uint32_t sampleRate, uint32_t dataBytes) {
  uint8_t hdr[44];
  const uint32_t chunkSize = 36 + dataBytes;
  const uint32_t byteRate  = sampleRate * 2;
  memcpy(hdr + 0,  "RIFF", 4);
  hdr[4]  = (uint8_t)(chunkSize & 0xFF);
  hdr[5]  = (uint8_t)((chunkSize >> 8) & 0xFF);
  hdr[6]  = (uint8_t)((chunkSize >> 16) & 0xFF);
  hdr[7]  = (uint8_t)((chunkSize >> 24) & 0xFF);
  memcpy(hdr + 8,  "WAVE", 4);
  memcpy(hdr + 12, "fmt ", 4);
  hdr[16] = 16; hdr[17] = 0; hdr[18] = 0; hdr[19] = 0; // PCM fmt chunk size
  hdr[20] = 1;  hdr[21] = 0;                           // PCM format
  hdr[22] = 1;  hdr[23] = 0;                           // Mono
  hdr[24] = (uint8_t)(sampleRate & 0xFF);
  hdr[25] = (uint8_t)((sampleRate >> 8) & 0xFF);
  hdr[26] = (uint8_t)((sampleRate >> 16) & 0xFF);
  hdr[27] = (uint8_t)((sampleRate >> 24) & 0xFF);
  hdr[28] = (uint8_t)(byteRate & 0xFF);
  hdr[29] = (uint8_t)((byteRate >> 8) & 0xFF);
  hdr[30] = (uint8_t)((byteRate >> 16) & 0xFF);
  hdr[31] = (uint8_t)((byteRate >> 24) & 0xFF);
  hdr[32] = 2;  hdr[33] = 0;                           // Block align
  hdr[34] = 16; hdr[35] = 0;                           // Bits per sample
  memcpy(hdr + 36, "data", 4);
  hdr[40] = (uint8_t)(dataBytes & 0xFF);
  hdr[41] = (uint8_t)((dataBytes >> 8) & 0xFF);
  hdr[42] = (uint8_t)((dataBytes >> 16) & 0xFF);
  hdr[43] = (uint8_t)((dataBytes >> 24) & 0xFF);
  f.seek(0);
  f.write(hdr, 44);
}

static void memo_close_internal() {
  if (s_memo_rec && s_memo_file) {
    if (sd_ready()) {
      if (s_memo_chunk && s_memo_chunk_pos > 0) {
        s_memo_file.write(reinterpret_cast<const uint8_t*>(s_memo_chunk), s_memo_chunk_pos * 2);
        s_memo_data_bytes += (uint32_t)(s_memo_chunk_pos * 2);
      }
      writeWavHeader(s_memo_file, 8000, s_memo_data_bytes);
    }
    s_memo_file.close();
  } else if (s_memo_file) {
    s_memo_file.close();
  }
  if (s_memo_chunk) {
    free(s_memo_chunk);
    s_memo_chunk = nullptr;
  }
  s_memo_rec  = false;
  s_memo_play = false;
  s_memo_chunk_pos = 0;
  s_memo_data_bytes = 0;
}

static void update_derived_call_state() {
  CallState next = CALL_IDLE;
  if (s_cind_call) next = CALL_ACTIVE;
  else if (s_cind_setup == 1) next = CALL_INCOMING;
  else if (s_cind_setup == 2) next = CALL_OUTGOING;
  if (next == CALL_ACTIVE && s_st.call_state != CALL_ACTIVE) {
    s_st.call_start_ms = hfp_now_ms();
    s_st.call_held = false;
  }
  if (next == CALL_IDLE) s_st.call_held = false;
  s_st.call_state = next;
}

static uint16_t ring_used_locked(const TinyRing* r) {
  int d = (int)r->head - (int)r->tail;
  return (uint16_t)(d < 0 ? d + RING_CAP : d);
}

static void ring_push(TinyRing* r, const uint8_t* data, uint16_t len) {
  portENTER_CRITICAL(&s_ring_mux);
  for (uint16_t i = 0; i < len; i++) {
    if (ring_used_locked(r) >= r->cap) {
      r->tail = (uint16_t)((r->tail + 1) % RING_CAP);
      s_st.overruns++;
    }
    r->buf[r->head] = data[i];
    r->head = (uint16_t)((r->head + 1) % RING_CAP);
  }
  portEXIT_CRITICAL(&s_ring_mux);
}

static uint16_t ring_pop(TinyRing* r, uint8_t* out, uint16_t len) {
  uint16_t got = 0;
  portENTER_CRITICAL(&s_ring_mux);
  while (got < len && r->tail != r->head) {
    out[got++] = r->buf[r->tail];
    r->tail = (uint16_t)((r->tail + 1) % RING_CAP);
  }
  if (got < len) s_st.underruns++;
  portEXIT_CRITICAL(&s_ring_mux);
  if (got < len) memset(out + got, 0, len - got);
  return got;
}

static void ring_flush(TinyRing* r) {
  portENTER_CRITICAL(&s_ring_mux);
  r->head = 0;
  r->tail = 0;
  portEXIT_CRITICAL(&s_ring_mux);
}

static void apply_amp_pins(AudioOutput out, bool powerOn) {
  if (!powerOn) {
    if (PIN_SPK_SD >= 0) gpio_set_level((gpio_num_t)PIN_SPK_SD, 0);
    if (PIN_EAR_SD >= 0) gpio_set_level((gpio_num_t)PIN_EAR_SD, 0);
    return;
  }
  if (PIN_SPK_SD >= 0) gpio_set_level((gpio_num_t)PIN_SPK_SD, (out == AUDIO_OUT_SPEAKER) ? 1 : 0);
  if (PIN_EAR_SD >= 0) gpio_set_level((gpio_num_t)PIN_EAR_SD, (out == AUDIO_OUT_EARPIECE) ? 1 : 0);
}

static void i2s_stop_channels() {
  apply_amp_pins(s_st.output, false);
  if (s_tx_chan) { i2s_channel_disable(s_tx_chan); i2s_del_channel(s_tx_chan); s_tx_chan = nullptr; }
  if (s_rx_chan) { i2s_channel_disable(s_rx_chan); i2s_del_channel(s_rx_chan); s_rx_chan = nullptr; }
  s_i2s_active = false;
}

static void i2s_start_channels(uint32_t sample_rate) {
  i2s_stop_channels();
  s_cur_rate = sample_rate;
  const uint16_t cap = (sample_rate >= 16000) ? 720 : 360;
  s_rx_ring.cap = cap;
  s_tx_ring.cap = cap;
  ring_flush(&s_rx_ring);
  ring_flush(&s_tx_ring);

  i2s_chan_config_t ccfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  ccfg.dma_desc_num  = 3;
  ccfg.dma_frame_num = (sample_rate >= 16000) ? 120 : 60;
  if (i2s_new_channel(&ccfg, &s_tx_chan, &s_rx_chan) != ESP_OK) {
    s_tx_chan = nullptr;
    s_rx_chan = nullptr;
    return;
  }

  i2s_std_config_t std = {
      .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
      .gpio_cfg = {
          .mclk = I2S_GPIO_UNUSED,
          .bclk = (gpio_num_t)PIN_I2S_BCLK,
          .ws   = (gpio_num_t)PIN_I2S_WS,
          .dout = (gpio_num_t)PIN_I2S_DOUT,
          .din  = (gpio_num_t)PIN_I2S_DIN,
          .invert_flags = {false, false, false},
      },
  };
  if (i2s_channel_init_std_mode(s_tx_chan, &std) != ESP_OK ||
      i2s_channel_init_std_mode(s_rx_chan, &std) != ESP_OK ||
      i2s_channel_enable(s_tx_chan) != ESP_OK ||
      i2s_channel_enable(s_rx_chan) != ESP_OK) {
    Serial.println("[hfp] I2S init/enable failed");
    i2s_stop_channels();
    return;
  }
  s_i2s_active = true;
}

static void save_last_bda(const uint8_t bda[6]) {
  Preferences p;
  if (p.begin("baseos_bt", false)) { p.putBytes("last_bda", bda, 6); p.end(); }
}

static bool load_last_bda(uint8_t bda[6]) {
  Preferences p;
  bool ok = false;
  if (p.begin("baseos_bt", true)) { ok = (p.getBytes("last_bda", bda, 6) == 6); p.end(); }
  return ok;
}

static void audio_rt_task(void* arg) {
  (void)arg;
  int32_t mic32[128];
  int32_t spk32[128];
  int16_t mic16[128];
  int16_t spk16[128];
  uint32_t tone_phase = 0;

  for (;;) {
    // Handle Voice Memo start/stop commands cleanly inside audio task
    MemoCmd cmd = MEMO_CMD_NONE;
    char reqPath[64] = "";
    portENTER_CRITICAL(&s_memo_mux);
    if (s_memo_cmd != MEMO_CMD_NONE) {
      cmd = s_memo_cmd;
      s_memo_cmd = MEMO_CMD_NONE;
      strncpy(reqPath, s_memo_req_path, sizeof(reqPath) - 1);
      reqPath[sizeof(reqPath) - 1] = '\0';
    }
    portEXIT_CRITICAL(&s_memo_mux);

    if (cmd != MEMO_CMD_NONE) {
      memo_close_internal();
      if (cmd == MEMO_CMD_REC && s_st.call_state == CALL_IDLE && sd_ready()) {
        s_memo_chunk = reinterpret_cast<int16_t*>(malloc(MEMO_CHUNK_SAMPLES * sizeof(int16_t)));
        if (s_memo_chunk) {
          if (!SD.exists("/memos")) SD.mkdir("/memos");
          s_memo_file = SD.open(reqPath, FILE_WRITE);
          if (s_memo_file) {
            writeWavHeader(s_memo_file, 8000, 0);
            s_memo_data_bytes = 0;
            s_memo_chunk_pos = 0;
            s_memo_start_ms = hfp_now_ms();
            s_memo_rec = true;
            s_want_rate = 8000;
            s_reconfig_req = true;
          } else {
            free(s_memo_chunk);
            s_memo_chunk = nullptr;
          }
        }
      } else if (cmd == MEMO_CMD_PLAY && s_st.call_state == CALL_IDLE && sd_ready()) {
        s_memo_file = SD.open(reqPath, FILE_READ);
        if (s_memo_file && s_memo_file.size() > 44) {
          s_memo_file.seek(44);
          s_memo_start_ms = hfp_now_ms();
          s_memo_play = true;
          s_want_rate = 8000;
          s_reconfig_req = true;
        } else if (s_memo_file) {
          s_memo_file.close();
        }
      }
    }

    // Automatically yield Voice Memo if a phone call starts!
    if ((s_memo_rec || s_memo_play) && s_st.call_state != CALL_IDLE) {
      memo_close_internal();
    }

    const bool need_ring  = (s_st.call_state == CALL_INCOMING && !s_st.audio_connected && !s_silent_mode);
    const bool need_tone  = (s_test_tone_target >= 0);
    const bool need_alarm = (s_alarm_tone && s_st.call_state == CALL_IDLE);
    const bool need_sos   = (s_sos_siren  && s_st.call_state == CALL_IDLE);
    const bool need_memo  = (s_memo_rec || s_memo_play);
    const bool need_audio = (s_st.audio_connected || s_st.loopback_active || need_ring || need_tone || need_alarm || need_sos || need_memo);

    if (!need_audio) {
      if (s_i2s_active) i2s_stop_channels();
      s_st.mic_level = 0;
      vTaskDelay(pdMS_TO_TICKS(25));
      continue;
    }

    if (!s_i2s_active || s_reconfig_req) {
      s_reconfig_req = false;
      i2s_start_channels(s_want_rate);
      if (!s_i2s_active) {
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }
    }

    // 1. One-shot test tone
    if (need_tone) {
      const AudioOutput tgt = (AudioOutput)s_test_tone_target;
      s_test_tone_target = -1;
      apply_amp_pins(tgt, true);
      for (int i = 0; i < 60; i++) {
        const int16_t s = (int16_t)(7000.0f * sinf(2.0f * 3.14159f * 800.0f * (float)i / (float)s_cur_rate));
        spk32[i] = ((int32_t)s) << 16;
      }
      size_t w = 0;
      for (int k = 0; k < 25 && s_tx_chan; k++) i2s_channel_write(s_tx_chan, spk32, 60 * sizeof(int32_t), &w, pdMS_TO_TICKS(20));
      continue;
    }

    // 2. Incoming call ringtone / Alarm chime / SOS siren
    if (need_ring || need_alarm || need_sos) {
      apply_amp_pins(AUDIO_OUT_SPEAKER, true);
      const uint32_t ms = hfp_now_ms();
      float f1 = 784.0f, f2 = 1046.5f;
      bool on = false;
      if (need_ring) {
        const uint32_t cyc = ms % 2000UL;
        on = (cyc < 400UL) || (cyc >= 600UL && cyc < 1000UL);
      } else if (need_sos) {
        on = ((ms % 500UL) < 420UL);
        f1 = ((ms / 500UL) & 1) ? 1400.0f : 900.0f;
        f2 = f1;
      } else { // alarm / timer chime
        const uint32_t cyc = ms % 1000UL;
        on = (cyc < 180UL) || (cyc >= 260UL && cyc < 440UL);
        f1 = 880.0f; f2 = 1174.6f;
      }
      for (int i = 0; i < 60; i++) {
        int16_t s = 0;
        if (on) {
          const float t = (float)(tone_phase++) / (float)s_cur_rate;
          const float wave = 0.5f * (sinf(2.0f * 3.14159f * f1 * t) + sinf(2.0f * 3.14159f * f2 * t));
          s = (int16_t)((need_sos ? 11000.0f : 8000.0f) * wave);
        }
        spk32[i] = ((int32_t)s) << 16;
      }
      size_t w = 0;
      if (s_tx_chan) i2s_channel_write(s_tx_chan, spk32, 60 * sizeof(int32_t), &w, pdMS_TO_TICKS(15));
      continue;
    }

    // 3. Offline Voice Memo Recording (8 kHz 16-bit mono WAV)
    if (s_memo_rec) {
      if (!sd_ready() || !s_memo_chunk || !s_memo_file) {
        memo_close_internal();
        continue;
      }
      apply_amp_pins(s_st.output, false);
      size_t rx_got = 0;
      if (s_rx_chan) i2s_channel_read(s_rx_chan, mic32, 60 * sizeof(int32_t), &rx_got, pdMS_TO_TICKS(15));
      const int n = (int)(rx_got / 4);
      int32_t peak = 0;
      for (int i = 0; i < n; i++) {
        int32_t v = (mic32[i] >> 16);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        int32_t av = v < 0 ? -v : v;
        if (av > peak) peak = av;
        s_memo_chunk[s_memo_chunk_pos++] = (int16_t)v;
        if (s_memo_chunk_pos >= MEMO_CHUNK_SAMPLES) {
          if (sd_ready() && s_memo_file) {
            s_memo_file.write(reinterpret_cast<const uint8_t*>(s_memo_chunk), MEMO_CHUNK_SAMPLES * 2);
            s_memo_data_bytes += MEMO_CHUNK_SAMPLES * 2;
          }
          s_memo_chunk_pos = 0;
        }
      }
      s_st.mic_level = (peak > 8000) ? 3 : ((peak > 2500) ? 2 : ((peak > 600) ? 1 : 0));
      continue;
    }

    // 4. Offline Voice Memo Playback
    if (s_memo_play) {
      if (!sd_ready() || !s_memo_file) {
        memo_close_internal();
        continue;
      }
      apply_amp_pins(s_st.output, true);
      const size_t got = s_memo_file.read(reinterpret_cast<uint8_t*>(spk16), 60 * 2);
      if (got == 0) {
        memo_close_internal();
        continue;
      }
      const int n = (int)(got / 2);
      const int32_t vol = (int32_t)s_st.volume;
      for (int i = 0; i < n; i++) {
        int32_t s = (spk16[i] * vol) / 15;
        spk32[i] = s << 16;
      }
      size_t w = 0;
      if (s_tx_chan) i2s_channel_write(s_tx_chan, spk32, (size_t)(n * 4), &w, pdMS_TO_TICKS(15));
      continue;
    }

    // 5. Full-duplex HFP voice or local mic loopback
    apply_amp_pins(s_st.output, true);
    const int samples = (s_cur_rate >= 16000) ? 120 : 60;
    const uint16_t bytes16 = (uint16_t)(samples * 2);
    const uint16_t bytes32 = (uint16_t)(samples * 4);
    size_t rx_got = 0, tx_sent = 0;

    if (s_rx_chan) i2s_channel_read(s_rx_chan, mic32, bytes32, &rx_got, pdMS_TO_TICKS(15));
    int got_samples = (int)(rx_got / 4);
    if (got_samples > samples) got_samples = samples;

    int32_t peak = 0;
    const bool far_duck = (s_st.output == AUDIO_OUT_SPEAKER && hfp_now_ms() < s_far_end_hold_ms);
    for (int i = 0; i < got_samples; i++) {
      int32_t v = s_st.mic_muted ? 0 : (mic32[i] >> 16);
      if (s_st.output == AUDIO_OUT_SPEAKER) v >>= 1;
      if (far_duck) v >>= 2;
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      mic16[i] = (int16_t)v;
      int32_t av = v < 0 ? -v : v;
      if (av > peak) peak = av;
    }
    s_st.mic_level = (peak > 8000) ? 3 : ((peak > 2500) ? 2 : ((peak > 600) ? 1 : 0));

    if (s_st.loopback_active) {
      if (got_samples > 0) memcpy(spk16, mic16, (size_t)got_samples * 2);
      if (got_samples < samples) memset(spk16 + got_samples, 0, (size_t)(samples - got_samples) * 2);
    } else {
      if (got_samples > 0) {
        ring_push(&s_tx_ring, reinterpret_cast<const uint8_t*>(mic16), (uint16_t)(got_samples * 2));
        esp_hf_client_outgoing_data_ready();
      }
      ring_pop(&s_rx_ring, reinterpret_cast<uint8_t*>(spk16), bytes16);
    }

    int32_t far_peak = 0;
    const int32_t vol = s_amp_ramping ? 0 : (int32_t)s_st.volume;
    for (int i = 0; i < samples; i++) {
      int32_t s = (spk16[i] * vol) / 15;
      spk32[i] = s << 16;
      int32_t as = s < 0 ? -s : s;
      if (as > far_peak) far_peak = as;
    }
    if (far_peak > 3000) s_far_end_hold_ms = hfp_now_ms() + 150;

    if (s_tx_chan) i2s_channel_write(s_tx_chan, spk32, bytes32, &tx_sent, pdMS_TO_TICKS(15));
  }
}

static void hf_incoming_data_cb(const uint8_t* buf, uint32_t sz) {
  if (buf && sz > 0) ring_push(&s_rx_ring, buf, (uint16_t)(sz > 240 ? 240 : sz));
}

static uint32_t hf_outgoing_data_cb(uint8_t* buf, uint32_t sz) {
  if (!buf || sz == 0) return 0;
  return ring_pop(&s_tx_ring, buf, (uint16_t)(sz > 240 ? 240 : sz));
}

static void hf_client_cb(esp_hf_client_cb_event_t ev, esp_hf_client_cb_param_t* p) {
  switch (ev) {
    case ESP_HF_CLIENT_CONNECTION_STATE_EVT:
      s_st.bt_connected = (p->conn_stat.state == ESP_HF_CLIENT_CONNECTION_STATE_SLC_CONNECTED);
      if (s_st.bt_connected) save_last_bda(p->conn_stat.remote_bda);
      else {
        s_st.audio_connected = false;
        s_st.phone_name[0] = '\0';
        s_st.caller_num[0] = '\0';
        s_cind_call = false;
        s_cind_setup = 0;
        update_derived_call_state();
      }
      break;
    case ESP_HF_CLIENT_AUDIO_STATE_EVT: {
      const bool on = (p->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED ||
                       p->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC);
      s_st.wideband_msbc = (p->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC);
      s_st.audio_connected = on;
      if (on) {
        s_want_rate = s_st.wideband_msbc ? 16000 : 8000;
        s_reconfig_req = true;
      }
      break;
    }
    case ESP_HF_CLIENT_CIND_CALL_EVT:
      s_cind_call = (p->call.status == ESP_HF_CALL_STATUS_CALL_IN_PROGRESS);
      update_derived_call_state();
      break;
    case ESP_HF_CLIENT_CIND_CALL_SETUP_EVT:
      if (p->call_setup.status == ESP_HF_CALL_SETUP_STATUS_INCOMING) s_cind_setup = 1;
      else if (p->call_setup.status == ESP_HF_CALL_SETUP_STATUS_OUTGOING_DIALING ||
               p->call_setup.status == ESP_HF_CALL_SETUP_STATUS_OUTGOING_ALERTING) s_cind_setup = 2;
      else s_cind_setup = 0;
      update_derived_call_state();
      break;
    case ESP_HF_CLIENT_CIND_CALL_HELD_EVT:
      s_st.call_held = (p->call_held.status != ESP_HF_CALL_HELD_STATUS_NONE);
      break;
    case ESP_HF_CLIENT_CLIP_EVT:
      if (p->clip.number) {
        strncpy(s_st.caller_num, p->clip.number, sizeof(s_st.caller_num) - 1);
        s_st.caller_num[sizeof(s_st.caller_num) - 1] = '\0';
      }
      break;
    case ESP_HF_CLIENT_CIND_SIGNAL_STRENGTH_EVT: s_st.phone_signal = p->signal_strength.value; break;
    case ESP_HF_CLIENT_CIND_BATTERY_LEVEL_EVT:   s_st.phone_battery = p->battery_level.value; break;
    case ESP_HF_CLIENT_VOLUME_CONTROL_EVT:
      if (p->volume_control.type == ESP_HF_VOLUME_CONTROL_TARGET_SPK)
        s_st.volume = (uint8_t)(p->volume_control.volume > 15 ? 15 : p->volume_control.volume);
      break;
    default: break;
  }
}

static void gap_cb(esp_bt_gap_cb_event_t ev, esp_bt_gap_cb_param_t* p) {
  if (ev == ESP_BT_GAP_CFM_REQ_EVT) {
    snprintf(s_st.ssp_code, sizeof(s_st.ssp_code), "%06lu", (unsigned long)p->cfm_req.num_val);
    s_st.pairing_mode = true;
    esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, true);
  } else if (ev == ESP_BT_GAP_AUTH_CMPL_EVT) {
    s_st.pairing_mode = false;
    if (p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
      strncpy(s_st.phone_name, reinterpret_cast<const char*>(p->auth_cmpl.device_name), sizeof(s_st.phone_name) - 1);
      s_st.phone_name[sizeof(s_st.phone_name) - 1] = '\0';
      save_last_bda(p->auth_cmpl.bda);
    }
  }
}
#endif

void hfp_init() {
  memset(&s_st, 0, sizeof(s_st));
  s_st.output = AUDIO_OUT_EARPIECE;
  s_st.volume = 10;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (PIN_SPK_SD >= 0) { gpio_set_direction((gpio_num_t)PIN_SPK_SD, GPIO_MODE_OUTPUT); gpio_set_level((gpio_num_t)PIN_SPK_SD, 0); }
  if (PIN_EAR_SD >= 0) { gpio_set_direction((gpio_num_t)PIN_EAR_SD, GPIO_MODE_OUTPUT); gpio_set_level((gpio_num_t)PIN_EAR_SD, 0); }

  // Note: esp_bt_controller_mem_release(ESP_BT_MODE_BLE) is called once early in setup()
  // via settings_releaseBluetoothRam() before controller init.
  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  esp_err_t err = ESP_OK;
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
    err = esp_bt_controller_init(&bt_cfg);
    if (err != ESP_OK) Serial.printf("[hfp] bt_controller_init err=%d\n", (int)err);
  }
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) Serial.printf("[hfp] bt_controller_enable err=%d\n", (int)err);
  }
  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_UNINITIALIZED) {
    err = esp_bluedroid_init();
    if (err != ESP_OK) Serial.printf("[hfp] bluedroid_init err=%d\n", (int)err);
  }
  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED) {
    err = esp_bluedroid_enable();
    if (err != ESP_OK) Serial.printf("[hfp] bluedroid_enable err=%d\n", (int)err);
  }

  esp_bt_sp_param_t param_type = ESP_BT_SP_IOCAP_MODE;
  esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;
  esp_bt_gap_set_security_param(param_type, &iocap, sizeof(uint8_t));

  esp_bt_gap_set_device_name(BT_DEVICE_NAME);
  esp_bt_gap_register_callback(gap_cb);
  esp_hf_client_register_callback(hf_client_cb);
  esp_hf_client_init();
  esp_hf_client_register_data_callback(hf_incoming_data_cb, hf_outgoing_data_cb);
  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

  uint8_t lastBda[6];
  if (load_last_bda(lastBda)) esp_hf_client_connect(lastBda);

  if (xTaskCreatePinnedToCore(audio_rt_task, "hfp_aud", 6144, nullptr, configMAX_PRIORITIES - 2, nullptr, 0) != pdPASS) {
    Serial.println("[hfp] FAILED to create audio_rt_task");
  } else {
    Serial.println("[hfp] Bluetooth Classic HFP + Audio ready");
  }
#endif
}

const HfpState& hfp_state() { return s_st; }

void hfp_dial(const char* num) {
  if (!num || !num[0]) return;
  strncpy(s_st.caller_num, num, sizeof(s_st.caller_num) - 1);
  s_st.caller_num[sizeof(s_st.caller_num) - 1] = '\0';
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (s_st.bt_connected) esp_hf_client_dial(num);
#endif
}

void hfp_redial()      {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (s_st.bt_connected) esp_hf_client_dial(nullptr);
#endif
}
void hfp_answer()      {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (s_st.bt_connected) esp_hf_client_answer_call();
#endif
}
void hfp_hangup()      {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (s_st.bt_connected) esp_hf_client_reject_call();
#endif
}
void hfp_toggle_hold() {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (s_st.bt_connected) {
    esp_hf_client_send_chld_cmd(ESP_HF_CHLD_TYPE_HOLD_ACC, 0);
    s_st.call_held = !s_st.call_held;
  }
#endif
}
void hfp_send_dtmf(char ch) {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (s_st.bt_connected) esp_hf_client_send_dtmf(ch);
#else
  (void)ch;
#endif
}

void hfp_set_mute(bool muted)    { s_st.mic_muted = muted; }
void hfp_set_silent(bool silent) { s_silent_mode = silent; }
void hfp_set_alarm_tone(bool on) { s_alarm_tone = on; }
void hfp_set_sos_siren(bool on)  { s_sos_siren  = on; }

void hfp_set_volume(uint8_t v) {
  s_st.volume = v > 15 ? 15 : v;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (s_st.bt_connected) esp_hf_client_volume_update(ESP_HF_VOLUME_CONTROL_TARGET_SPK, s_st.volume);
#endif
}

void hfp_set_output(AudioOutput out) {
  if (s_st.output == out) return;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  s_amp_ramping = true;
  vTaskDelay(pdMS_TO_TICKS(10));
  s_st.output = out;
  apply_amp_pins(out, s_i2s_active);
  vTaskDelay(pdMS_TO_TICKS(10));
  s_amp_ramping = false;
#else
  s_st.output = out;
#endif
}

void hfp_start_pairing() {
  s_st.pairing_mode = true;
  snprintf(s_st.ssp_code, sizeof(s_st.ssp_code), "------");
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
#endif
}

void hfp_set_loopback(bool on) {
  s_st.loopback_active = on;
  if (on) s_st.output = AUDIO_OUT_EARPIECE;
}

void hfp_play_test_tone(AudioOutput target) {
  s_st.output = target;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  s_test_tone_target = (int8_t)target;
#endif
}

bool hfp_memo_start_rec(const char* path) {
  if (!path || !path[0] || !sd_ready() || s_st.call_state != CALL_IDLE) return false;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  portENTER_CRITICAL(&s_memo_mux);
  strncpy(s_memo_req_path, path, sizeof(s_memo_req_path) - 1);
  s_memo_req_path[sizeof(s_memo_req_path) - 1] = '\0';
  s_memo_cmd = MEMO_CMD_REC;
  portEXIT_CRITICAL(&s_memo_mux);
  return true;
#else
  return false;
#endif
}

void hfp_memo_stop_rec()  {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  portENTER_CRITICAL(&s_memo_mux);
  s_memo_cmd = MEMO_CMD_STOP;
  portEXIT_CRITICAL(&s_memo_mux);
#endif
}
bool hfp_memo_is_rec()    { return s_memo_rec; }

bool hfp_memo_start_play(const char* path) {
  if (!path || !path[0] || !sd_ready() || s_st.call_state != CALL_IDLE) return false;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  portENTER_CRITICAL(&s_memo_mux);
  strncpy(s_memo_req_path, path, sizeof(s_memo_req_path) - 1);
  s_memo_req_path[sizeof(s_memo_req_path) - 1] = '\0';
  s_memo_cmd = MEMO_CMD_PLAY;
  portEXIT_CRITICAL(&s_memo_mux);
  return true;
#else
  return false;
#endif
}

void hfp_memo_stop_play() {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  portENTER_CRITICAL(&s_memo_mux);
  s_memo_cmd = MEMO_CMD_STOP;
  portEXIT_CRITICAL(&s_memo_mux);
#endif
}
bool hfp_memo_is_play()   { return s_memo_play; }

uint32_t hfp_memo_elapsed_sec() {
  if (!s_memo_rec && !s_memo_play) return 0;
  const int32_t d = (int32_t)(millis() - s_memo_start_ms);
  return d > 0 ? (uint32_t)d / 1000UL : 0;
}
