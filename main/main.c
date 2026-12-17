#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/dac_oneshot.h"
#include "driver/gptimer.h"
#include "esp_adc/adc_continuous.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_err.h"
#include "esp_gap_bt_api.h"
#include "esp_hf_client_api.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "RETRO_HFP";

/* ---------------------- Hardware & Audio Constants ---------------------- */
#define BT_DEVICE_NAME          "RetroBrick-HFP"
#define MIC_ADC_UNIT            ADC_UNIT_1
#define MIC_ADC_CHANNEL         ADC_CHANNEL_6          /* GPIO 34 (input-only) */
#define MIC_ADC_SAMPLE_HZ       32000                  /* >= 20 kHz ESP32 min; 4x CVSD, 2x mSBC */
#define ADC_FRAME_BYTES         128                    /* 64 samples * 2 bytes = 2 ms @ 32 kHz */
#define ADC_STORE_BYTES         512                    /* 8 ms max DMA backlog */

#define SPK_DAC_CHAN            DAC_CHAN_0             /* GPIO 25 */
#define GPTIMER_RES_HZ          2000000                /* Exact 8 kHz (250) & 16 kHz (125) */

#define SPK_RING_SIZE           2048                   /* Power of 2 */
#define SPK_RING_MASK           (SPK_RING_SIZE - 1)
#define MIC_RING_SIZE           2048                   /* Power of 2 */
#define MIC_RING_MASK           (MIC_RING_SIZE - 1)

/* Tight low-latency targets (consumer-only trimming, zero dual-core race) */
#define MIC_TARGET_MS           15                     /* ~2 SCO frames (7.5 ms each) */
#define MIC_MAX_MS              25                     /* Trim back to MIC_TARGET_MS if exceeded */
#define SPK_TARGET_MS           15
#define SPK_MAX_MS              30

#define DC_BLOCK_R              0.985f                 /* Fixed HPF: ~19 Hz @ 8k, ~38 Hz @ 16k */
#define DEFAULT_MIC_GAIN        16                     /* Fixed multiplier (no AGC) */
#define DEFAULT_SPK_VOL         12                     /* 0..15 */

#define NVS_NAMESPACE           "hfp_cfg"
#define NVS_KEY_PEER_BDA        "peer_bda"

/* ---------------------- True Single-Writer SPSC Rings ------------------- */
/* Producer ONLY writes *_head. Consumer ONLY writes *_tail. */
static uint8_t s_spk_ring[SPK_RING_SIZE];
static volatile uint32_t s_spk_head = 0;
static volatile uint32_t s_spk_tail = 0;

static int16_t s_mic_ring[MIC_RING_SIZE];
static volatile uint32_t s_mic_head = 0;
static volatile uint32_t s_mic_tail = 0;

/* ---------------------- Shared Audio / Tone State ----------------------- */
static adc_continuous_handle_t s_adc_handle = NULL;
static dac_oneshot_handle_t s_dac_handle = NULL;
static gptimer_handle_t s_dac_timer = NULL;

static int8_t s_sine_lut[256]; /* Kept in DRAM (.bss) for ISR safety */

static volatile bool s_sco_active = false;
static volatile uint32_t s_sample_rate = 8000;
static volatile uint32_t s_mic_decim = 4;              /* 32000 / 8000 = 4 */
static volatile uint32_t s_spk_target_samples = 120;   /* Updated when rate changes */
static volatile uint32_t s_spk_max_samples = 240;

static volatile int32_t s_adc_mid = 2048;              /* Updated on startup calibration */
static volatile int32_t s_mic_gain = DEFAULT_MIC_GAIN; /* Fixed integer gain (no AGC) */
static volatile int32_t s_spk_vol = DEFAULT_SPK_VOL;   /* 0..15 */

static volatile bool s_test_tone_active = false;
static volatile uint32_t s_test_tone_phase_inc = 0;
static volatile uint32_t s_test_tone_ticks_left = 0;

static volatile bool s_ringtone_active = false;
static volatile uint32_t s_ring_phase_a_inc = 0;
static volatile uint32_t s_ring_phase_b_inc = 0;
static volatile uint32_t s_ring_cadence_tick = 0;

static volatile uint32_t s_phase_a = 0;
static volatile uint32_t s_phase_b = 0;

/* Live diagnostic counters (visible via 'status') */
static volatile uint32_t s_adc_measured_hz = 0;
static volatile uint32_t s_sco_rx_pkts = 0;
static volatile uint32_t s_sco_tx_pkts = 0;
static volatile uint32_t s_sco_last_tx_len = 0;
static volatile uint32_t s_mic_trims = 0;
static volatile uint32_t s_mic_underruns = 0;
static volatile uint32_t s_spk_trims = 0;
static volatile int16_t s_last_mic_sample = 0;

/* Mic live monitor stats (for Serial 'mic' command) */
static volatile bool s_mic_mon_active = false;
static volatile uint32_t s_mon_count = 0;
static volatile int32_t s_mon_min = 4095;
static volatile int32_t s_mon_max = 0;
static volatile int64_t s_mon_sum = 0;
static volatile uint32_t s_mon_clips = 0;

/* ---------------------- Bluetooth Connection State ---------------------- */
static volatile bool s_slc_connected = false;
static volatile bool s_has_peer_bda = false;
static esp_bd_addr_t s_peer_bda = {0};

/* ---------------------- Ring Buffer Inline Helpers ---------------------- */
static inline uint32_t spk_ring_used(void) {
    uint32_t h = __atomic_load_n(&s_spk_head, __ATOMIC_ACQUIRE);
    uint32_t t = __atomic_load_n(&s_spk_tail, __ATOMIC_ACQUIRE);
    return (h - t) & SPK_RING_MASK;
}

static inline uint32_t mic_ring_used(void) {
    uint32_t h = __atomic_load_n(&s_mic_head, __ATOMIC_ACQUIRE);
    uint32_t t = __atomic_load_n(&s_mic_tail, __ATOMIC_ACQUIRE);
    return (h - t) & MIC_RING_MASK;
}

/* Fixed rational soft clipper: continuous value & slope at knee, bounded [-32767, 32767] */
static inline int16_t soft_clip_i16(int32_t x) {
    const int32_t knee = 24000;
    const int32_t head = 8767; /* 24000 + 8767 = 32767 */
    if (x > knee) {
        int64_t excess = (int64_t)(x - knee);
        return (int16_t)(knee + (int32_t)((head * excess) / (excess + head)));
    } else if (x < -knee) {
        int64_t excess = (int64_t)(-x - knee);
        return (int16_t)(-(knee + (int32_t)((head * excess) / (excess + head))));
    }
    return (int16_t)x;
}

static inline uint32_t calc_phase_inc(uint32_t freq_hz, uint32_t sample_rate_hz) {
    return (uint32_t)(((uint64_t)freq_hz << 32) / sample_rate_hz);
}

/* ---------------------- NVS Helpers (Paired Phone) ---------------------- */
static void nvs_save_peer_bda(const esp_bd_addr_t bda) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, NVS_KEY_PEER_BDA, bda, sizeof(esp_bd_addr_t));
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "Saved peer MAC to NVS: %02X:%02X:%02X:%02X:%02X:%02X",
                 bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
    }
}

static bool nvs_load_peer_bda(esp_bd_addr_t out_bda) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = sizeof(esp_bd_addr_t);
    esp_err_t err = nvs_get_blob(h, NVS_KEY_PEER_BDA, out_bda, &len);
    nvs_close(h);
    return (err == ESP_OK && len == sizeof(esp_bd_addr_t));
}

static void nvs_clear_peer_bda(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, NVS_KEY_PEER_BDA);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---------------------- GPTimer ISR -> DAC GPIO 25 ---------------------- */
static bool IRAM_ATTR dac_timer_on_alarm_cb(gptimer_handle_t timer,
                                            const gptimer_alarm_event_data_t *edata,
                                            void *user_ctx) {
    (void)timer;
    (void)edata;
    (void)user_ctx;

    uint8_t out = 128; /* Midpoint silence */

    if (s_test_tone_active) {
        uint32_t p = s_phase_a;
        out = (uint8_t)(128 + ((s_sine_lut[p >> 24] * 3) / 4));
        s_phase_a = p + s_test_tone_phase_inc;
        if (s_test_tone_ticks_left > 0) {
            s_test_tone_ticks_left--;
            if (s_test_tone_ticks_left == 0) {
                s_test_tone_active = false;
            }
        }
    } else if (s_ringtone_active) {
        uint32_t sr = s_sample_rate;
        uint32_t period_ticks = sr * 3; /* 3.0 s total cycle */
        uint32_t t = s_ring_cadence_tick;
        /* Classic double-ring cadence: 0.4s ON, 0.2s OFF, 0.4s ON, 2.0s OFF */
        bool on = (t < (sr * 4 / 10)) ||
                  (t >= (sr * 6 / 10) && t < sr);
        if (on) {
            uint32_t pa = s_phase_a;
            uint32_t pb = s_phase_b;
            int32_t mix = ((int32_t)s_sine_lut[pa >> 24] + (int32_t)s_sine_lut[pb >> 24]) / 3;
            out = (uint8_t)(128 + mix);
            s_phase_a = pa + s_ring_phase_a_inc;
            s_phase_b = pb + s_ring_phase_b_inc;
        }
        t++;
        if (t >= period_ticks) {
            t = 0;
        }
        s_ring_cadence_tick = t;
    } else if (s_sco_active) {
        uint32_t head = __atomic_load_n(&s_spk_head, __ATOMIC_ACQUIRE);
        uint32_t tail = __atomic_load_n(&s_spk_tail, __ATOMIC_RELAXED);
        uint32_t used = (head - tail) & SPK_RING_MASK;

        /* Consumer-only latency trim (lock-free safe) */
        if (used > s_spk_max_samples) {
            tail = (head - s_spk_target_samples) & SPK_RING_MASK;
            s_spk_trims++;
        }

        if (tail != head) {
            out = s_spk_ring[tail];
            __atomic_store_n(&s_spk_tail, (tail + 1) & SPK_RING_MASK, __ATOMIC_RELEASE);
        }
    } else {
        /* When SCO is idle, keep tail caught up to head without racing producer */
        uint32_t head = __atomic_load_n(&s_spk_head, __ATOMIC_ACQUIRE);
        __atomic_store_n(&s_spk_tail, head, __ATOMIC_RELEASE);
    }

    dac_oneshot_output_voltage(s_dac_handle, out);
    return false;
}

static void update_tone_increments(uint32_t rate_hz) {
    s_ring_phase_a_inc = calc_phase_inc(440, rate_hz);
    s_ring_phase_b_inc = calc_phase_inc(554, rate_hz);
}

static void audio_set_sample_rate(uint32_t rate_hz) {
    if (rate_hz != 8000 && rate_hz != 16000) {
        return;
    }
    s_sample_rate = rate_hz;
    s_mic_decim = MIC_ADC_SAMPLE_HZ / rate_hz; /* Exact: 4 for 8k, 2 for 16k */
    s_spk_target_samples = (rate_hz * SPK_TARGET_MS) / 1000;
    s_spk_max_samples = (rate_hz * SPK_MAX_MS) / 1000;
    update_tone_increments(rate_hz);

    if (s_dac_timer != NULL) {
        gptimer_stop(s_dac_timer);
        gptimer_set_raw_count(s_dac_timer, 0);
        gptimer_alarm_config_t alarm_cfg = {
            .alarm_count = GPTIMER_RES_HZ / rate_hz, /* 250 @ 8k, 125 @ 16k */
            .reload_count = 0,
            .flags.auto_reload_on_alarm = true,
        };
        ESP_ERROR_CHECK(gptimer_set_alarm_action(s_dac_timer, &alarm_cfg));
        ESP_ERROR_CHECK(gptimer_start(s_dac_timer));
    }
    ESP_LOGI(TAG, "Audio rate set to %lu Hz (ADC decimation %lux)",
             (unsigned long)rate_hz, (unsigned long)s_mic_decim);
}

static void init_sine_lut(void) {
    for (int i = 0; i < 256; i++) {
        s_sine_lut[i] = (int8_t)lroundf(120.0f * sinf((2.0f * (float)M_PI * i) / 256.0f));
    }
}

static void audio_hw_init(void) {
    init_sine_lut();

    /* 1. DAC oneshot on GPIO 25 (does NOT claim I2S0) */
    dac_oneshot_config_t dac_cfg = {
        .chan_id = SPK_DAC_CHAN,
    };
    ESP_ERROR_CHECK(dac_oneshot_new_channel(&dac_cfg, &s_dac_handle));
    ESP_ERROR_CHECK(dac_oneshot_output_voltage(s_dac_handle, 128));

    /* 2. GPTimer at 2 MHz for exact 8 kHz / 16 kHz DAC updates */
    gptimer_config_t timer_cfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = GPTIMER_RES_HZ,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(gptimer_new_timer(&timer_cfg, &s_dac_timer));
    gptimer_event_callbacks_t cbs = {
        .on_alarm = dac_timer_on_alarm_cb,
    };
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(s_dac_timer, &cbs, NULL));
    ESP_ERROR_CHECK(gptimer_enable(s_dac_timer));
    audio_set_sample_rate(8000);

    /* 3. ADC continuous DMA exclusively owns I2S0 on GPIO 34 (ADC1_CH6) */
    adc_continuous_handle_cfg_t adc_hdl_cfg = {
        .max_store_buf_size = ADC_STORE_BYTES,
        .conv_frame_size = ADC_FRAME_BYTES,
    };
    ESP_ERROR_CHECK(adc_continuous_new_handle(&adc_hdl_cfg, &s_adc_handle));

    static adc_digi_pattern_config_t pattern = {
        .atten = ADC_ATTEN_DB_12,
        .channel = MIC_ADC_CHANNEL,
        .unit = MIC_ADC_UNIT,
        .bit_width = ADC_BITWIDTH_12,
    };
    adc_continuous_config_t adc_cfg = {
        .pattern_num = 1,
        .adc_pattern = &pattern,
        .sample_freq_hz = MIC_ADC_SAMPLE_HZ,
        .conv_mode = ADC_CONV_SINGLE_UNIT_1,
        .format = ADC_DIGI_OUTPUT_FORMAT_TYPE1,
    };
    ESP_ERROR_CHECK(adc_continuous_config(s_adc_handle, &adc_cfg));
    ESP_ERROR_CHECK(adc_continuous_start(s_adc_handle));
}

/* ---------------------- ADC Capture + Fixed DSP Task -------------------- */
static void adc_mic_task(void *arg) {
    (void)arg;
    uint8_t raw_buf[ADC_FRAME_BYTES];
    uint32_t out_len = 0;

    /* Startup settling + midpoint calibration (first ~300 ms ignored, next 4000 samples averaged) */
    uint32_t warmup_left = (MIC_ADC_SAMPLE_HZ * 3) / 10;
    uint32_t cal_left = 4000;
    int64_t cal_sum = 0;
    bool calibrated = false;

    uint32_t decim_acc = 0;
    uint32_t decim_cnt = 0;
    float dc_prev_x = 0.0f;
    float dc_prev_y = 0.0f;

    /* Measure actual ADC hardware sampling rate every 1 second */
    int64_t rate_t0 = esp_timer_get_time();
    uint32_t rate_samples = 0;

    while (1) {
        esp_err_t err = adc_continuous_read(s_adc_handle, raw_buf, sizeof(raw_buf), &out_len, 20);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            continue;
        }
        if (out_len == 0) {
            continue;
        }

        for (uint32_t i = 0; i + SOC_ADC_DIGI_RESULT_BYTES <= out_len; i += SOC_ADC_DIGI_RESULT_BYTES) {
            adc_digi_output_data_t *p = (adc_digi_output_data_t *)&raw_buf[i];
            if (p->type1.channel != MIC_ADC_CHANNEL) {
                continue;
            }
            int32_t sample = (int32_t)p->type1.data;
            rate_samples++;

            /* Live monitor accumulation for 'mic' bench command */
            if (s_mic_mon_active) {
                if (sample < s_mon_min) s_mon_min = sample;
                if (sample > s_mon_max) s_mon_max = sample;
                s_mon_sum += sample;
                if (sample <= 5 || sample >= 4090) s_mon_clips++;
                s_mon_count++;
            }

            if (warmup_left > 0) {
                warmup_left--;
                continue;
            }
            if (!calibrated) {
                cal_sum += sample;
                cal_left--;
                if (cal_left == 0) {
                    s_adc_mid = (int32_t)(cal_sum / 4000);
                    calibrated = true;
                    ESP_LOGI(TAG, "ADC baseline midpoint calibrated: %ld (expect ~1800-2250 @1.65V)",
                             (long)s_adc_mid);
                }
                continue;
            }

            /* Boxcar oversampling decimation (anti-alias + SNR boost) */
            decim_acc += (uint32_t)sample;
            decim_cnt++;
            uint32_t target_decim = s_mic_decim;
            if (decim_cnt < target_decim) {
                continue;
            }
            int32_t avg = (int32_t)(decim_acc / decim_cnt);
            decim_acc = 0;
            decim_cnt = 0;

            if (!s_sco_active) {
                continue;
            }

            /* Center around calibrated midpoint + fixed 1-pole high-pass DC blocker */
            float x = (float)(avg - s_adc_mid);
            float y = x - dc_prev_x + DC_BLOCK_R * dc_prev_y;
            dc_prev_x = x;
            dc_prev_y = y;

            /* Fixed gain + C1-continuous soft clipping (no AGC) */
            int32_t scaled = (int32_t)(y * (float)s_mic_gain);
            int16_t pcm_out = soft_clip_i16(scaled);

            /* Producer-only write to s_mic_head (never touches s_mic_tail) */
            uint32_t head = __atomic_load_n(&s_mic_head, __ATOMIC_RELAXED);
            uint32_t tail = __atomic_load_n(&s_mic_tail, __ATOMIC_ACQUIRE);
            uint32_t next = (head + 1) & MIC_RING_MASK;
            if (next != tail) {
                s_mic_ring[head] = pcm_out;
                __atomic_store_n(&s_mic_head, next, __ATOMIC_RELEASE);
            }
        }

        int64_t now = esp_timer_get_time();
        if (now - rate_t0 >= 1000000) {
            s_adc_measured_hz = (uint32_t)(((uint64_t)rate_samples * 1000000ULL) / (uint64_t)(now - rate_t0));
            rate_samples = 0;
            rate_t0 = now;
        }
    }
}

/* ---------------------- HFP Audio Data Callbacks ------------------------ */
static void bt_hf_incoming_cb(const uint8_t *buf, uint32_t len) {
    if (!s_sco_active || buf == NULL || len < 2) {
        return;
    }

    s_sco_rx_pkts++;
    int32_t vol = s_spk_vol;
    uint32_t samples = len / 2;

    /* Producer-only write to s_spk_head (never touches s_spk_tail) */
    uint32_t head = __atomic_load_n(&s_spk_head, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&s_spk_tail, __ATOMIC_ACQUIRE);

    for (uint32_t i = 0; i < samples; i++) {
        int16_t s = (int16_t)((uint16_t)buf[i * 2] | ((uint16_t)buf[i * 2 + 1] << 8));
        int32_t scaled = ((int32_t)s * vol) / 15;
        int16_t limited = soft_clip_i16(scaled);
        uint8_t dac_byte = (uint8_t)((limited >> 8) + 128);

        uint32_t next = (head + 1) & SPK_RING_MASK;
        if (next != tail) {
            s_spk_ring[head] = dac_byte;
            head = next;
        }
    }
    __atomic_store_n(&s_spk_head, head, __ATOMIC_RELEASE);

    /* Pace outgoing TX strictly 1-to-1 with incoming phone SCO clock */
    esp_hf_client_outgoing_data_ready();
}

static uint32_t bt_hf_outgoing_cb(uint8_t *buf, uint32_t len) {
    s_sco_tx_pkts++;
    s_sco_last_tx_len = len;
    uint32_t samples = len / 2;

    uint32_t head = __atomic_load_n(&s_mic_head, __ATOMIC_ACQUIRE);
    uint32_t tail = __atomic_load_n(&s_mic_tail, __ATOMIC_RELAXED);

    if (s_sco_active) {
        uint32_t used = (head - tail) & MIC_RING_MASK;
        uint32_t max_q = (s_sample_rate * MIC_MAX_MS) / 1000;
        uint32_t target_q = (s_sample_rate * MIC_TARGET_MS) / 1000;
        if (target_q < samples) {
            target_q = samples;
        }
        if (max_q < samples * 2) {
            max_q = samples * 2;
        }

        /* Consumer-only latency trim: drop stale audio cleanly without race */
        if (used > max_q) {
            tail = (head - target_q) & MIC_RING_MASK;
            s_mic_trims++;
        }
    }

    int16_t last = s_last_mic_sample;
    for (uint32_t i = 0; i < samples; i++) {
        int16_t s = 0;
        if (s_sco_active) {
            if (tail != head) {
                s = s_mic_ring[tail];
                tail = (tail + 1) & MIC_RING_MASK;
                last = s;
            } else {
                /* Hold last sample on brief underrun instead of popping to zero */
                s = last;
                s_mic_underruns++;
            }
        }
        buf[i * 2] = (uint8_t)(s & 0xFF);
        buf[i * 2 + 1] = (uint8_t)(((uint16_t)s >> 8) & 0xFF);
    }
    s_last_mic_sample = last;
    __atomic_store_n(&s_mic_tail, tail, __ATOMIC_RELEASE);

    return len;
}

/* ---------------------- BT GAP & HFP Client Callbacks ------------------- */
static void bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Pairing/Auth OK with: %s", param->auth_cmpl.device_name);
        } else {
            ESP_LOGW(TAG, "Pairing/Auth FAILED, status=%d", param->auth_cmpl.stat);
        }
        break;

    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "SSP Confirm Req (num=%06lu) -> auto-accepting",
                 (unsigned long)param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;

    case ESP_BT_GAP_PIN_REQ_EVT: {
        ESP_LOGI(TAG, "Legacy PIN req -> replying 0000");
        esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
        esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        break;
    }

    default:
        break;
    }
}

static void bt_hf_client_cb(esp_hf_client_cb_event_t event, esp_hf_client_cb_param_t *param) {
    switch (event) {
    case ESP_HF_CLIENT_PROF_STATE_EVT:
        if (param->prof_stat.state == ESP_HF_INIT_SUCCESS) {
            ESP_LOGI(TAG, "HFP Client init SUCCESS -> enabling discoverable pairing mode");
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        }
        break;

    case ESP_HF_CLIENT_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "HFP SLC state=%d", param->conn_stat.state);
        if (param->conn_stat.state == ESP_HF_CLIENT_CONNECTION_STATE_SLC_CONNECTED) {
            s_slc_connected = true;
            memcpy(s_peer_bda, param->conn_stat.remote_bda, sizeof(esp_bd_addr_t));
            s_has_peer_bda = true;
            nvs_save_peer_bda(s_peer_bda);
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            ESP_LOGI(TAG, "SLC CONNECTED! Ready for calls (commands: dial, ans, hang, status)");
        } else if (param->conn_stat.state == ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED) {
            s_slc_connected = false;
            s_sco_active = false;
            s_ringtone_active = false;
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            ESP_LOGI(TAG, "SLC DISCONNECTED -> discoverable again");
        }
        break;

    case ESP_HF_CLIENT_AUDIO_STATE_EVT:
        ESP_LOGI(TAG, "HFP Audio state=%d", param->audio_stat.state);
        if (param->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED) {
            s_sco_active = false;
            audio_set_sample_rate(8000);
            s_ringtone_active = false;
            s_sco_rx_pkts = 0;
            s_sco_tx_pkts = 0;
            s_mic_trims = 0;
            s_mic_underruns = 0;
            s_spk_trims = 0;
            /* Flush any stale samples before enabling SCO */
            __atomic_store_n(&s_mic_tail, __atomic_load_n(&s_mic_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
            s_sco_active = true;
            ESP_LOGI(TAG, "SCO audio ON: CVSD 8,000 Hz");
        } else if (param->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC) {
            s_sco_active = false;
            audio_set_sample_rate(16000);
            s_ringtone_active = false;
            s_sco_rx_pkts = 0;
            s_sco_tx_pkts = 0;
            s_mic_trims = 0;
            s_mic_underruns = 0;
            s_spk_trims = 0;
            __atomic_store_n(&s_mic_tail, __atomic_load_n(&s_mic_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
            s_sco_active = true;
            ESP_LOGI(TAG, "SCO audio ON: mSBC/WBS 16,000 Hz");
        } else if (param->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_DISCONNECTED) {
            s_sco_active = false;
            ESP_LOGI(TAG, "SCO audio OFF");
        }
        break;

    case ESP_HF_CLIENT_RING_IND_EVT:
        ESP_LOGI(TAG, "RING!");
        if (!s_sco_active) {
            s_ring_cadence_tick = 0;
            s_ringtone_active = true;
        }
        break;

    case ESP_HF_CLIENT_CLIP_EVT:
        ESP_LOGI(TAG, "Incoming Caller ID: %s", param->clip.number ? param->clip.number : "unknown");
        break;

    case ESP_HF_CLIENT_CIND_CALL_EVT:
        ESP_LOGI(TAG, "Call status=%d", param->call.status);
        if (param->call.status == 1 || param->call.status == 0) {
            s_ringtone_active = false;
        }
        break;

    case ESP_HF_CLIENT_CIND_CALL_SETUP_EVT:
        ESP_LOGI(TAG, "Call setup status=%d", param->call_setup.status);
        if (param->call_setup.status == ESP_HF_CALL_SETUP_STATUS_INCOMING) {
            if (!s_sco_active) {
                s_ring_cadence_tick = 0;
                s_ringtone_active = true;
            }
        } else if (param->call_setup.status == ESP_HF_CALL_SETUP_STATUS_IDLE) {
            s_ringtone_active = false;
        }
        break;

    case ESP_HF_CLIENT_VOLUME_CONTROL_EVT:
        ESP_LOGI(TAG, "HFP volume sync: target=%d vol=%d",
                 param->volume_control.type, param->volume_control.volume);
        break;

    default:
        break;
    }
}

static void bt_hfp_init(void) {
    /* Free BLE controller memory since we only run BT Classic */
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    ESP_ERROR_CHECK(esp_bt_gap_register_callback(bt_gap_cb));
    ESP_ERROR_CHECK(esp_bt_gap_set_device_name(BT_DEVICE_NAME));

    /* SSP "Just Works" (NoInputNoOutput) */
    esp_bt_sp_param_t param_type = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    ESP_ERROR_CHECK(esp_bt_gap_set_security_param(param_type, &iocap, sizeof(uint8_t)));

    ESP_ERROR_CHECK(esp_hf_client_register_callback(bt_hf_client_cb));
    ESP_ERROR_CHECK(esp_hf_client_register_data_callback(bt_hf_incoming_cb, bt_hf_outgoing_cb));
    ESP_ERROR_CHECK(esp_hf_client_init());
}

/* ---------------------- Serial Bench & MVP Control Task ----------------- */
static void run_mic_monitor(void) {
    ESP_LOGI(TAG, "Mic monitor (5 seconds) on GPIO 34 (actual=%lu Hz, mid=%ld)...",
             (unsigned long)s_adc_measured_hz, (long)s_adc_mid);
    for (int sec = 1; sec <= 5; sec++) {
        s_mon_min = 4095;
        s_mon_max = 0;
        s_mon_sum = 0;
        s_mon_clips = 0;
        s_mon_count = 0;
        s_mic_mon_active = true;
        vTaskDelay(pdMS_TO_TICKS(1000));
        s_mic_mon_active = false;

        uint32_t cnt = s_mon_count;
        int32_t mn = s_mon_min;
        int32_t mx = s_mon_max;
        int32_t mid = cnt ? (int32_t)(s_mon_sum / (int64_t)cnt) : 0;
        int32_t p2p = (mx >= mn) ? (mx - mn) : 0;
        ESP_LOGI(TAG, "[%ds] min=%ld max=%ld mid=%ld p2p=%ld clips=%lu (n=%lu)",
                 sec, (long)mn, (long)mx, (long)mid, (long)p2p,
                 (unsigned long)s_mon_clips, (unsigned long)cnt);
    }
}

static void handle_cmd(const char *cmd) {
    if (strcmp(cmd, "help") == 0) {
        printf("\nCommands:\n"
               "  mic            - Live GPIO 34 min/max/mid/p2p for 5 s\n"
               "  tone [hz]      - Play 3 s test sine on GPIO 25 (default 440 Hz)\n"
               "  ring / ringoff - Test retro dual-tone ringtone on GPIO 25\n"
               "  mgain <1..64>  - Set fixed mic gain (no AGC, default 16)\n"
               "  vol <0..15>    - Set speaker volume scale\n"
               "  dial <number>  - Place call via HFP\n"
               "  redial         - Redial last number\n"
               "  ans            - Answer incoming call\n"
               "  hang           - Reject/hang up call\n"
               "  conn           - Reconnect to phone saved in NVS\n"
               "  unpair         - Clear saved phone & make discoverable\n"
               "  status         - Show BT/audio/latency stats\n\n");
    } else if (strcmp(cmd, "mic") == 0) {
        run_mic_monitor();
    } else if (strncmp(cmd, "tone", 4) == 0) {
        uint32_t hz = 440;
        if (strlen(cmd) > 5) {
            int parsed = atoi(cmd + 5);
            if (parsed >= 100 && parsed <= 3500) hz = (uint32_t)parsed;
        }
        s_ringtone_active = false;
        s_test_tone_phase_inc = calc_phase_inc(hz, s_sample_rate);
        s_test_tone_ticks_left = s_sample_rate * 3;
        s_test_tone_active = true;
        ESP_LOGI(TAG, "Playing %lu Hz test tone for 3 s on GPIO 25", (unsigned long)hz);
    } else if (strcmp(cmd, "ring") == 0) {
        s_test_tone_active = false;
        s_ring_cadence_tick = 0;
        s_ringtone_active = true;
        ESP_LOGI(TAG, "Ringtone ON");
    } else if (strcmp(cmd, "ringoff") == 0) {
        s_ringtone_active = false;
        ESP_LOGI(TAG, "Ringtone OFF");
    } else if (strncmp(cmd, "mgain ", 6) == 0) {
        int g = atoi(cmd + 6);
        if (g >= 1 && g <= 64) {
            s_mic_gain = g;
            ESP_LOGI(TAG, "Fixed mic gain set to %d", g);
        } else {
            ESP_LOGW(TAG, "Use mgain 1..64");
        }
    } else if (strncmp(cmd, "vol ", 4) == 0) {
        int v = atoi(cmd + 4);
        if (v >= 0 && v <= 15) {
            s_spk_vol = v;
            if (s_slc_connected) {
                esp_hf_client_volume_update(ESP_HF_VOLUME_CONTROL_TARGET_SPK, v);
            }
            ESP_LOGI(TAG, "Speaker volume set to %d/15", v);
        } else {
            ESP_LOGW(TAG, "Use vol 0..15");
        }
    } else if (strncmp(cmd, "dial ", 5) == 0) {
        if (s_slc_connected) {
            esp_hf_client_dial(cmd + 5);
            ESP_LOGI(TAG, "Dialing %s...", cmd + 5);
        } else {
            ESP_LOGW(TAG, "Not connected (SLC down)");
        }
    } else if (strcmp(cmd, "redial") == 0) {
        if (s_slc_connected) {
            esp_hf_client_dial(NULL);
            ESP_LOGI(TAG, "Redialing last number...");
        }
    } else if (strcmp(cmd, "ans") == 0) {
        if (s_slc_connected) {
            s_ringtone_active = false;
            esp_hf_client_answer_call();
            ESP_LOGI(TAG, "Answering call");
        }
    } else if (strcmp(cmd, "hang") == 0) {
        if (s_slc_connected) {
            s_ringtone_active = false;
            esp_hf_client_reject_call();
            ESP_LOGI(TAG, "Hanging up / rejecting call");
        }
    } else if (strcmp(cmd, "conn") == 0) {
        if (s_has_peer_bda) {
            ESP_LOGI(TAG, "Connecting to saved peer %02X:%02X:%02X:%02X:%02X:%02X...",
                     s_peer_bda[0], s_peer_bda[1], s_peer_bda[2],
                     s_peer_bda[3], s_peer_bda[4], s_peer_bda[5]);
            esp_hf_client_connect(s_peer_bda);
        } else {
            ESP_LOGW(TAG, "No phone saved in NVS yet; pair from Android first");
        }
    } else if (strcmp(cmd, "unpair") == 0) {
        if (s_slc_connected) {
            esp_hf_client_disconnect(s_peer_bda);
        }
        nvs_clear_peer_bda();
        s_has_peer_bda = false;
        memset(s_peer_bda, 0, sizeof(s_peer_bda));
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        ESP_LOGI(TAG, "Cleared saved phone; discoverable as '%s'", BT_DEVICE_NAME);
    } else if (strcmp(cmd, "status") == 0) {
        uint32_t sr = s_sample_rate ? s_sample_rate : 8000;
        uint32_t mq = mic_ring_used();
        uint32_t sq = spk_ring_used();
        ESP_LOGI(TAG,
                 "SLC=%d SCO=%d rate=%luHz adc_actual=%luHz mid=%ld mgain=%ld vol=%ld",
                 s_slc_connected, s_sco_active, (unsigned long)sr,
                 (unsigned long)s_adc_measured_hz, (long)s_adc_mid,
                 (long)s_mic_gain, (long)s_spk_vol);
        ESP_LOGI(TAG,
                 "mic_q=%lu (%lums) spk_q=%lu (%lums) rx=%lu tx=%lu tx_len=%luB trims=%lu/%lu underrun=%lu",
                 (unsigned long)mq, (unsigned long)((mq * 1000) / sr),
                 (unsigned long)sq, (unsigned long)((sq * 1000) / sr),
                 (unsigned long)s_sco_rx_pkts, (unsigned long)s_sco_tx_pkts,
                 (unsigned long)s_sco_last_tx_len,
                 (unsigned long)s_mic_trims, (unsigned long)s_spk_trims,
                 (unsigned long)s_mic_underruns);
    } else if (cmd[0] != '\0') {
        ESP_LOGW(TAG, "Unknown cmd '%s' (type 'help')", cmd);
    }
}

static void console_task(void *arg) {
    (void)arg;
    char line[96];
    size_t pos = 0;

    printf("\nRetroBrick HFP v2 (low-latency) ready. Type 'help' for commands.\n");
    while (1) {
        int ch = fgetc(stdin);
        if (ch == EOF) {
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (pos > 0) {
                line[pos] = '\0';
                handle_cmd(line);
                pos = 0;
            }
        } else if (pos < sizeof(line) - 1) {
            line[pos++] = (char)ch;
        }
    }
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    s_has_peer_bda = nvs_load_peer_bda(s_peer_bda);

    audio_hw_init();
    xTaskCreatePinnedToCore(adc_mic_task, "adc_mic_task", 4096, NULL, 6, NULL, 1);

    bt_hfp_init();
    xTaskCreatePinnedToCore(console_task, "console_task", 4096, NULL, 3, NULL, 0);
}
