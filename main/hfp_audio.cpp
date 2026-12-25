#include <string.h>
#include <stdio.h>
#include <math.h>
#include "sdkconfig.h"
#include "baseos_config.h"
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

#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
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
static uint32_t s_cur_rate = 8000;
static volatile bool s_amp_ramping = false;
static uint32_t s_far_end_hold_ms = 0;

static uint32_t hfp_now_ms() { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

static uint16_t ring_used(const TinyRing* r) {
  int d = (int)r->head - (int)r->tail;
  return (uint16_t)(d < 0 ? d + RING_CAP : d);
}

static void ring_push(TinyRing* r, const uint8_t* data, uint16_t len) {
  for (uint16_t i = 0; i < len; i++) {
    if (ring_used(r) >= r->cap) {
      r->tail = (uint16_t)((r->tail + 1) % RING_CAP);
      s_st.overruns++;
    }
    r->buf[r->head] = data[i];
    r->head = (uint16_t)((r->head + 1) % RING_CAP);
  }
}

static uint16_t ring_pop(TinyRing* r, uint8_t* out, uint16_t len) {
  uint16_t got = 0;
  while (got < len && r->tail != r->head) {
    out[got++] = r->buf[r->tail];
    r->tail = (uint16_t)((r->tail + 1) % RING_CAP);
  }
  if (got < len) {
    memset(out + got, 0, len - got);
    s_st.underruns++;
  }
  return got;
}

static void ring_flush(TinyRing* r) { r->head = r->tail = 0; }

static void apply_amp_pins(AudioOutput out) {
  if (PIN_SPK_SD >= 0) gpio_set_level((gpio_num_t)PIN_SPK_SD, (out == AUDIO_OUT_SPEAKER) ? 1 : 0);
  if (PIN_EAR_SD >= 0) gpio_set_level((gpio_num_t)PIN_EAR_SD, (out == AUDIO_OUT_EARPIECE) ? 1 : 0);
}

static void i2s_reconfig(uint32_t sample_rate) {
  s_cur_rate = sample_rate;
  const uint16_t cap = (sample_rate >= 16000) ? 720 : 360;
  s_rx_ring.cap = cap;
  s_tx_ring.cap = cap;
  ring_flush(&s_rx_ring);
  ring_flush(&s_tx_ring);

  if (s_tx_chan) { i2s_channel_disable(s_tx_chan); i2s_del_channel(s_tx_chan); s_tx_chan = nullptr; }
  if (s_rx_chan) { i2s_channel_disable(s_rx_chan); i2s_del_channel(s_rx_chan); s_rx_chan = nullptr; }

  i2s_chan_config_t ccfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  ccfg.dma_desc_num  = 3;
  ccfg.dma_frame_num = (sample_rate >= 16000) ? 120 : 60; // exact 7.5 ms DMA frames
  if (i2s_new_channel(&ccfg, &s_tx_chan, &s_rx_chan) != ESP_OK) return;

  i2s_std_config_t std = {
      .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
      .gpio_cfg = {
          .mclk = I2S_GPIO_UNUSED,
          .bclk = (gpio_num_t)PIN_I2S_BCLK,
          .ws   = (gpio_num_t)PIN_I2S_WS,
          .dout = (gpio_num_t)PIN_I2S_DOUT,
          .din  = (gpio_num_t)PIN_I2S_DIN,
          .invert_flags = {false, false, false},
      },
  };
  i2s_channel_init_std_mode(s_tx_chan, &std);
  i2s_channel_init_std_mode(s_rx_chan, &std);
  i2s_channel_enable(s_tx_chan);
  i2s_channel_enable(s_rx_chan);
}

static void audio_rt_task(void* arg) {
  (void)arg;
  int16_t mic_pcm[128];
  int16_t spk_pcm[128];
  for (;;) {
    if (!s_st.audio_connected && !s_st.loopback_active) {
      s_st.mic_level = 0;
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    const uint16_t frame_bytes = (s_cur_rate >= 16000) ? 240 : 120;
    size_t rx_got = 0, tx_sent = 0;

    if (s_rx_chan) i2s_channel_read(s_rx_chan, mic_pcm, frame_bytes, &rx_got, pdMS_TO_TICKS(15));
    const int samples = (int)(rx_got / 2);

    int32_t peak = 0;
    const bool far_duck = (s_st.output == AUDIO_OUT_SPEAKER && hfp_now_ms() < s_far_end_hold_ms);
    for (int i = 0; i < samples; i++) {
      int32_t v = s_st.mic_muted ? 0 : mic_pcm[i];
      if (s_st.output == AUDIO_OUT_SPEAKER) v >>= 1;
      if (far_duck) v >>= 2;
      mic_pcm[i] = (int16_t)v;
      int32_t av = v < 0 ? -v : v;
      if (av > peak) peak = av;
    }
    s_st.mic_level = (peak > 8000) ? 3 : ((peak > 2500) ? 2 : ((peak > 600) ? 1 : 0));

    if (s_st.loopback_active) {
      memcpy(spk_pcm, mic_pcm, rx_got);
    } else {
      ring_push(&s_tx_ring, reinterpret_cast<const uint8_t*>(mic_pcm), (uint16_t)rx_got);
      ring_pop(&s_rx_ring, reinterpret_cast<uint8_t*>(spk_pcm), frame_bytes);
    }

    int32_t far_peak = 0;
    const int32_t vol = s_amp_ramping ? 0 : (int32_t)s_st.volume;
    for (int i = 0; i < (int)(frame_bytes / 2); i++) {
      int32_t s = (spk_pcm[i] * vol) / 15;
      spk_pcm[i] = (int16_t)s;
      int32_t as = s < 0 ? -s : s;
      if (as > far_peak) far_peak = as;
    }
    if (far_peak > 3000) s_far_end_hold_ms = hfp_now_ms() + 150;

    if (s_tx_chan) i2s_channel_write(s_tx_chan, spk_pcm, frame_bytes, &tx_sent, pdMS_TO_TICKS(15));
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
      if (!s_st.bt_connected) {
        s_st.audio_connected = false;
        s_st.call_state = CALL_IDLE;
      }
      break;
    case ESP_HF_CLIENT_AUDIO_STATE_EVT: {
      const bool on = (p->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED ||
                       p->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC);
      s_st.wideband_msbc = (p->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC);
      s_st.audio_connected = on;
      if (on) {
        i2s_reconfig(s_st.wideband_msbc ? 16000 : 8000);
        apply_amp_pins(s_st.output);
      }
      break;
    }
    case ESP_HF_CLIENT_CIND_CALL_EVT:
      if (p->call.status == ESP_HF_CALL_STATUS_CALL_IN_PROGRESS) {
        if (s_st.call_state != CALL_ACTIVE) s_st.call_start_ms = hfp_now_ms();
        s_st.call_state = CALL_ACTIVE;
      } else {
        s_st.call_state = CALL_IDLE;
      }
      break;
    case ESP_HF_CLIENT_CIND_CALL_SETUP_EVT:
      if (p->call_setup.status == ESP_HF_CALL_SETUP_STATUS_INCOMING) s_st.call_state = CALL_INCOMING;
      else if (p->call_setup.status == ESP_HF_CALL_SETUP_STATUS_OUTGOING_DIALING ||
               p->call_setup.status == ESP_HF_CALL_SETUP_STATUS_OUTGOING_ALERTING) s_st.call_state = CALL_OUTGOING;
      break;
    case ESP_HF_CLIENT_CLIP_EVT:
      if (p->clip.number) {
        strncpy(s_st.caller_num, p->clip.number, sizeof(s_st.caller_num) - 1);
        s_st.caller_num[sizeof(s_st.caller_num) - 1] = '\0';
      }
      break;
    case ESP_HF_CLIENT_CIND_SIGNAL_STRENGTH_EVT:
      s_st.phone_signal = p->signal_strength.value;
      break;
    case ESP_HF_CLIENT_CIND_BATTERY_LEVEL_EVT:
      s_st.phone_battery = p->battery_level.value;
      break;
    case ESP_HF_CLIENT_VOLUME_CONTROL_EVT:
      if (p->volume_control.type == ESP_HF_VOLUME_CONTROL_TARGET_SPK) {
        s_st.volume = (uint8_t)(p->volume_control.volume > 15 ? 15 : p->volume_control.volume);
      }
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
  if (PIN_EAR_SD >= 0) { gpio_set_direction((gpio_num_t)PIN_EAR_SD, GPIO_MODE_OUTPUT); gpio_set_level((gpio_num_t)PIN_EAR_SD, 1); }

  esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  bt_cfg.mode = ESP_BT_MODE_CLASSIC_BT;   // must match the mode passed to enable()
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
    esp_bt_controller_init(&bt_cfg);
  }
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
    esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
  }
  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_UNINITIALIZED) esp_bluedroid_init();
  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED)   esp_bluedroid_enable();

  esp_bt_gap_set_device_name(BT_DEVICE_NAME);
  esp_bt_gap_register_callback(gap_cb);
  esp_hf_client_register_callback(hf_client_cb);
  esp_hf_client_init();
  esp_hf_client_register_data_callback(hf_incoming_data_cb, hf_outgoing_data_cb);
  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

  i2s_reconfig(8000);
  xTaskCreatePinnedToCore(audio_rt_task, "hfp_aud", 4096, nullptr, configMAX_PRIORITIES - 2, nullptr, 0);
#endif
}

const HfpState& hfp_state() { return s_st; }

void hfp_dial(const char* num) {
  if (!num || !num[0]) return;
  strncpy(s_st.caller_num, num, sizeof(s_st.caller_num) - 1);
  s_st.caller_num[sizeof(s_st.caller_num) - 1] = '\0';
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  esp_hf_client_dial(num);
#endif
}

void hfp_redial() {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  esp_hf_client_dial(nullptr);
#endif
}

void hfp_answer() {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  esp_hf_client_answer_call();
#endif
}

void hfp_hangup() {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  esp_hf_client_reject_call();
#endif
}

void hfp_send_dtmf(char ch) {
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  esp_hf_client_send_dtmf(ch);
#else
  (void)ch;
#endif
}

void hfp_set_mute(bool muted) { s_st.mic_muted = muted; }

void hfp_set_volume(uint8_t v) {
  s_st.volume = v > 15 ? 15 : v;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  esp_hf_client_volume_update(ESP_HF_VOLUME_CONTROL_TARGET_SPK, s_st.volume);
#endif
}

void hfp_set_output(AudioOutput out) {
  if (s_st.output == out) return;
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  s_amp_ramping = true;
  vTaskDelay(pdMS_TO_TICKS(10));
  s_st.output = out;
  apply_amp_pins(out);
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
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  if (on) { s_st.output = AUDIO_OUT_EARPIECE; apply_amp_pins(AUDIO_OUT_EARPIECE); }
#endif
}

void hfp_play_test_tone(AudioOutput target) {
  hfp_set_output(target);
#if defined(CONFIG_BT_HFP_CLIENT_ENABLE)
  int16_t tone[120];
  for (int i = 0; i < 120; i++) tone[i] = (int16_t)(6000.0f * sinf(2.0f * 3.14159f * 800.0f * (float)i / (float)s_cur_rate));
  size_t w = 0;
  for (int k = 0; k < 20 && s_tx_chan; k++) i2s_channel_write(s_tx_chan, tone, sizeof(tone), &w, pdMS_TO_TICKS(20));
#endif
}
