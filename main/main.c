/*
 * ESP32 Bluetooth Hands-Free (HFP) phone controller
 * ESP32 = headset (HF client), Android phone = audio gateway.
 *
 * Mic    : electret + LM358 module -> GPIO34 (ADC1_CH6), sampled 8 kHz
 * Speaker: GPIO25 (DAC ch0) -> 10uF cap -> PAM8403
 * Button : BOOT (GPIO0)  short press = answer (if ringing) / hang up
 * Serial : 115200 baud commands (see handle_cmd)
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_hf_client_api.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/gptimer.h"
#include "driver/dac_oneshot.h"
#include "esp_adc/adc_oneshot.h"

#define TAG "BT_PHONE"

#define DEVICE_NAME   "ESP32-Phone"
#define BUTTON_GPIO   GPIO_NUM_0
#define MIC_ADC_CH    ADC_CHANNEL_6      /* GPIO34 */
#define SAMPLE_RATE   8000               /* CVSD = 8 kHz, 16-bit mono */

/* Tunables (changeable at runtime via serial) */
static volatile int s_spk_vol  = 2;      /* 1..8, 2 = unity */
static volatile int s_mic_gain = 2;      /* 1..8 */

/* ---------- lock-free single-producer/single-consumer ring ---------- */
#define RB_SIZE 4096                      /* power of 2, in samples */
#define RB_MASK (RB_SIZE - 1)
typedef struct {
    int16_t buf[RB_SIZE];
    volatile uint32_t head;               /* written by producer */
    volatile uint32_t tail;               /* written by consumer */
} ring_t;

static ring_t spk_rb;                     /* BT task -> audio task */
static ring_t mic_rb;                     /* audio task -> BT task */

static inline uint32_t rb_count(ring_t *r) { return r->head - r->tail; }
static inline void rb_push(ring_t *r, int16_t v) {
    if (rb_count(r) >= RB_SIZE) return;
    r->buf[r->head & RB_MASK] = v;
    __sync_synchronize();
    r->head++;
}
static inline bool rb_pop(ring_t *r, int16_t *v) {
    if (rb_count(r) == 0) return false;
    *v = r->buf[r->tail & RB_MASK];
    __sync_synchronize();
    r->tail++;
    return true;
}

#define SPK_PRIME    240                  /* ~30 ms before playback starts */
#define SPK_MAX_LAT  1600                 /* ~200 ms: drop older audio */
#define SPK_TARGET   480
#define MIC_MAX_LAT  800
#define MIC_TARGET   240

/* ---------- state ---------- */
static volatile bool s_audio_active = false;
static volatile bool s_connected    = false;
static volatile bool s_ringing      = false;
static volatile bool s_in_call      = false;
static volatile bool s_dialing      = false;

static adc_oneshot_unit_handle_t s_adc;
static dac_oneshot_handle_t      s_dac;
static TaskHandle_t              s_audio_task;

/* ---------- 8 kHz audio engine ---------- */
static bool IRAM_ATTR on_timer_alarm(gptimer_handle_t t,
                                     const gptimer_alarm_event_data_t *e, void *u)
{
    BaseType_t hp = pdFALSE;
    vTaskNotifyGiveFromISR(s_audio_task, &hp);
    return hp == pdTRUE;
}

static void audio_task(void *arg)
{
    int32_t dc = 2048 << 8;               /* running DC estimate (Q8) */
    bool primed = false;

    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        int raw = 0;
        adc_oneshot_read(s_adc, MIC_ADC_CH, &raw);
        dc += ((raw << 8) - dc) >> 10;

        if (s_audio_active) {
            int32_t x = (raw - (dc >> 8)) * 16 * s_mic_gain;
            if (x > 32767) x = 32767;
            if (x < -32768) x = -32768;
            rb_push(&mic_rb, (int16_t)x);
        }

        uint8_t out = 128;
        if (s_audio_active) {
            uint32_t n = rb_count(&spk_rb);
            if (n > SPK_MAX_LAT) { spk_rb.tail += n - SPK_TARGET; n = SPK_TARGET; }
            if (!primed && n >= SPK_PRIME) primed = true;
            if (primed) {
                int16_t s;
                if (rb_pop(&spk_rb, &s)) {
                    int32_t v = ((s >> 8) * s_spk_vol) / 2;
                    if (v > 127) v = 127;
                    if (v < -127) v = -127;
                    out = (uint8_t)(128 + v);
                } else {
                    primed = false;
                }
            }
        } else {
            primed = false;
        }
        dac_oneshot_output_voltage(s_dac, out);
    }
}

static void audio_init(void)
{
    adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = ADC_UNIT_1 };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&ucfg, &s_adc));
    adc_oneshot_chan_cfg_t ccfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, MIC_ADC_CH, &ccfg));

    dac_oneshot_config_t dcfg = { .chan_id = DAC_CHAN_0 };   /* GPIO25 */
    ESP_ERROR_CHECK(dac_oneshot_new_channel(&dcfg, &s_dac));
    dac_oneshot_output_voltage(s_dac, 128);

    xTaskCreatePinnedToCore(audio_task, "audio", 4096, NULL,
                            configMAX_PRIORITIES - 2, &s_audio_task, 1);

    gptimer_handle_t gpt;
    gptimer_config_t tcfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,
    };
    ESP_ERROR_CHECK(gptimer_new_timer(&tcfg, &gpt));
    gptimer_alarm_config_t acfg = {
        .alarm_count = 1000000 / SAMPLE_RATE,   /* 125 us */
        .reload_count = 0,
        .flags.auto_reload_on_alarm = true,
    };
    ESP_ERROR_CHECK(gptimer_set_alarm_action(gpt, &acfg));
    gptimer_event_callbacks_t cbs = { .on_alarm = on_timer_alarm };
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(gpt, &cbs, NULL));
    ESP_ERROR_CHECK(gptimer_enable(gpt));
    ESP_ERROR_CHECK(gptimer_start(gpt));
}

/* ---------- HFP voice data (runs in BT task: keep it quick) ---------- */
static void hf_incoming_cb(const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        int16_t v;
        memcpy(&v, buf + i, 2);
        rb_push(&spk_rb, v);
    }
    /* phone sent a packet, so ask the stack to pull one from us */
    esp_hf_client_outgoing_data_ready();
}

static uint32_t hf_outgoing_cb(uint8_t *p, uint32_t sz)
{
    uint32_t avail = rb_count(&mic_rb);
    if (avail > MIC_MAX_LAT) mic_rb.tail += avail - MIC_TARGET;   /* trim stale */
    for (uint32_t i = 0; i + 1 < sz; i += 2) {
        int16_t v = 0;
        rb_pop(&mic_rb, &v);                                      /* 0 if empty */
        memcpy(p + i, &v, 2);
    }
    return sz;
}

/* ---------- HFP events ---------- */
static void hf_event_cb(esp_hf_client_cb_event_t event, esp_hf_client_cb_param_t *param)
{
    switch (event) {
    case ESP_HF_CLIENT_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "HFP connection state %d", param->conn_stat.state);
        s_connected = (param->conn_stat.state == ESP_HF_CLIENT_CONNECTION_STATE_SLC_CONNECTED);
        if (!s_connected) { s_ringing = s_in_call = s_dialing = false; }
        break;

    case ESP_HF_CLIENT_AUDIO_STATE_EVT:
        ESP_LOGI(TAG, "HFP audio state %d", param->audio_stat.state);
        if (param->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED ||
            param->audio_stat.state == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC) {
            spk_rb.tail = spk_rb.head;        /* flush while engine is idle */
            mic_rb.tail = mic_rb.head;
            s_audio_active = true;
        } else {
            s_audio_active = false;
        }
        break;

    case ESP_HF_CLIENT_CIND_CALL_EVT:
        s_in_call = (param->call.status == ESP_HF_CALL_STATUS_CALL_IN_PROGRESS);
        ESP_LOGI(TAG, "In call: %d", s_in_call);
        break;

    case ESP_HF_CLIENT_CIND_CALL_SETUP_EVT:
        s_ringing = (param->call_setup.status == ESP_HF_CALL_SETUP_STATUS_INCOMING);
        s_dialing = (param->call_setup.status == ESP_HF_CALL_SETUP_STATUS_OUTGOING_DIALING ||
                     param->call_setup.status == ESP_HF_CALL_SETUP_STATUS_OUTGOING_ALERTING);
        ESP_LOGI(TAG, "Call setup: ringing=%d dialing=%d", s_ringing, s_dialing);
        break;

    case ESP_HF_CLIENT_RING_IND_EVT:
        ESP_LOGI(TAG, "RING");
        break;

    case ESP_HF_CLIENT_CLIP_EVT:
        ESP_LOGI(TAG, "Caller: %s", param->clip.number);
        break;

    default:
        break;
    }
}

/* ---------- GAP (pairing) ---------- */
static void gap_event_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS)
            ESP_LOGI(TAG, "Paired with: %s", param->auth_cmpl.device_name);
        else
            ESP_LOGE(TAG, "Pairing failed, status %d", param->auth_cmpl.stat);
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:              /* Just Works / numeric compare */
        ESP_LOGI(TAG, "Pairing confirm, code %lu", (unsigned long)param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {            /* legacy pairing fallback */
        esp_bt_pin_code_t pin = { '0', '0', '0', '0' };
        esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        break;
    }
    default:
        break;
    }
}

/* ---------- call actions ---------- */
static void do_answer(void)  { ESP_LOGI(TAG, "Answer");  esp_hf_client_answer_call(); }
static void do_hangup(void)  { ESP_LOGI(TAG, "Hang up"); esp_hf_client_reject_call(); }
static void do_dial(const char *num)
{
    if (!s_connected) { ESP_LOGW(TAG, "Phone not connected"); return; }
    ESP_LOGI(TAG, "Dial %s", num);
    esp_hf_client_dial(num);
}

/* ---------- BOOT button ---------- */
static void button_task(void *arg)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    int last = 1;
    while (1) {
        int now = gpio_get_level(BUTTON_GPIO);
        if (last == 1 && now == 0) {
            vTaskDelay(pdMS_TO_TICKS(30));                 /* debounce */
            if (gpio_get_level(BUTTON_GPIO) == 0) {
                if (s_ringing)                       do_answer();
                else if (s_in_call || s_dialing)     do_hangup();
                else ESP_LOGI(TAG, "Button: nothing to do (connected=%d)", s_connected);
                while (gpio_get_level(BUTTON_GPIO) == 0) vTaskDelay(pdMS_TO_TICKS(20));
            }
        }
        last = now;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---------- serial console (use a USB serial app, 115200 baud) ----------
 *   dial 9876543210    place a call
 *   a                  answer
 *   h                  hang up
 *   v 1..8             speaker volume
 *   m 1..8             mic gain
 */
static void handle_cmd(char *line)
{
    char arg[48];
    int n;
    if (sscanf(line, "dial %47s", arg) == 1)      do_dial(arg);
    else if (line[0] == 'a')                      do_answer();
    else if (line[0] == 'h')                      do_hangup();
    else if (sscanf(line, "v %d", &n) == 1 && n >= 1 && n <= 8) { s_spk_vol = n;  ESP_LOGI(TAG, "spk vol %d", n); }
    else if (sscanf(line, "m %d", &n) == 1 && n >= 1 && n <= 8) { s_mic_gain = n; ESP_LOGI(TAG, "mic gain %d", n); }
    else ESP_LOGI(TAG, "Commands: dial <num> | a | h | v <1-8> | m <1-8>");
}

static void console_task(void *arg)
{
    uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0);
    char line[64];
    int len = 0;
    uint8_t c;
    while (1) {
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) == 1) {
            if (c == '\n' || c == '\r') {
                if (len) { line[len] = 0; handle_cmd(line); len = 0; }
            } else if (len < (int)sizeof(line) - 1) {
                line[len++] = (char)c;
            }
        }
    }
}

/* ---------- main ---------- */
void app_main(void)
{
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        r = nvs_flash_init();
    }
    ESP_ERROR_CHECK(r);

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    esp_bt_gap_register_callback(gap_event_cb);
    esp_bt_dev_set_device_name(DEVICE_NAME);

    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;           /* Just Works */
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(uint8_t));

    ESP_ERROR_CHECK(esp_hf_client_register_callback(hf_event_cb));
    ESP_ERROR_CHECK(esp_hf_client_init());
    esp_hf_client_register_data_callback(hf_incoming_cb, hf_outgoing_cb);

    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

    audio_init();
    xTaskCreate(button_task, "button", 3072, NULL, 5, NULL);
    xTaskCreate(console_task, "console", 3072, NULL, 4, NULL);

    ESP_LOGI(TAG, "Ready. Pair '%s' from Android Bluetooth settings.", DEVICE_NAME);
}
