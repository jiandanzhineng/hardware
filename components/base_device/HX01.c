#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "base_device.h"
#include "cJSON.h"
#include "device_common.h"
#include "device_serial_debug.h"
#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_continuous.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "hx01_dsp.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "HX01";

/* ---------- 硬件引脚与采样参数（42x34mm HX01 实板） ---------- */
#define HX01_MIC_ADC_CHANNEL    ADC_CHANNEL_4   /* GPIO4 */
#define HX01_BAT_ADC_CHANNEL    ADC_CHANNEL_3   /* GPIO3, 100k/100k 分压 (x2) */
#define HX01_KEY_GPIO           GPIO_NUM_9      /* SW2 / BOOT，低电平有效 */
#define HX01_LED_GPIO           GPIO_NUM_7      /* 蓝灯，低电平点亮 */

#define HX01_SAMPLE_FREQ_HZ     16000u
#define HX01_DMA_FRAME_BYTES    512u            /* 128 样本 × 4B (TYPE2) = 8ms */
#define HX01_DMA_BUF_BYTES      4096u
#define HX01_ADC_ATTEN          ADC_ATTEN_DB_12

#define HX01_REPORT_POLL_MS     10
#define HX01_KEY_DEBOUNCE_MS    30
#define HX01_IDLE_SUPPRESS_MS   3000            /* 连续静默 > 3s 暂停周期 update */
#define HX01_BAT_PERIOD_MS      30000           /* 每 30s 帧间隙采样一次电池 */
#define HX01_CAL_FRAMES         80              /* 80 帧 × 25ms = 2.0s 底噪校准 */

#define HX01_NVS_NS             "hx01"
#define HX01_NVS_KEY_SENS       "sensitivity"
#define HX01_NVS_KEY_ACT_EN     "action_en"
#define HX01_NVS_KEY_NOISE_X10  "noise_x10"

/* 与 components/Battery/Battery.c 保持一致的 11 点锂电电压查表 (mV) */
static const int s_bat_mv_table[11] = {
    3466, 3541, 3586, 3618, 3653, 3701, 3767, 3853, 3955, 4066, 4178
};

/* ---------- 设备属性表（顺序与 docs/设备定义/HX01设备定义.md 一致） ---------- */
device_property_t report_delay_ms_property;
device_property_t breath_state_property;
device_property_t breath_intensity_property;
device_property_t sensitivity_property;
device_property_t breath_action_en_property;
device_property_t button0_property;

extern device_property_t device_type_property;
extern device_property_t sleep_time_property;
extern device_property_t battery_property;

device_property_t *device_properties[] = {
    &device_type_property,
    &sleep_time_property,
    &battery_property,
    &report_delay_ms_property,
    &breath_state_property,
    &breath_intensity_property,
    &sensitivity_property,
    &breath_action_en_property,
    &button0_property,
};
DEVICE_PROPERTIES_NUM_DEFINE(device_properties);

/* ---------- 运行态 ---------- */
static hx01_dsp_ctx_t s_dsp;
static adc_continuous_handle_t s_adc_handle = NULL;
static TaskHandle_t s_audio_task_handle = NULL;
static TaskHandle_t s_report_task_handle = NULL;
static volatile bool s_running = false;
static StaticEventGroup_t s_hx01_eg_buf;
static EventGroupHandle_t s_hx01_eg = NULL;
static volatile esp_err_t s_audio_start_err = ESP_OK;

#define HX01_BIT_AUDIO_READY   BIT0
#define HX01_BIT_AUDIO_FAILED  BIT1
#define HX01_BIT_AUDIO_EXITED  BIT2
#define HX01_BIT_REPORT_EXITED BIT3

static void hx01_ensure_eg(void)
{
    if (!s_hx01_eg) {
        s_hx01_eg = xEventGroupCreateStatic(&s_hx01_eg_buf);
    }
}

#define HX01_EDGE_QUEUE_CAP     8

static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static int   s_shared_state = HX01_BREATH_NONE;
static int   s_shared_intensity = 0;
static uint8_t s_shared_edges[HX01_EDGE_QUEUE_CAP];
static int   s_shared_edge_count = 0;
static bool  s_shared_cal_done = false;
static float s_shared_noise_rms = 245.0f;

static volatile bool s_bat_sample_req = false;
static volatile bool s_cal_start_req = false;
static volatile int  s_pending_sensitivity = 50;
static volatile bool s_sens_dirty = false;

static int      s_last_raw_btn = 1;
static int      s_stable_btn = 1;
static uint64_t s_btn_change_ms = 0;

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

/* ---------- NVS 持久化 ---------- */
static void nvs_load_params(float *noise_rms, int *sens, int *action_en)
{
    nvs_handle_t h;
    if (nvs_open(HX01_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t v = 0;
    if (nvs_get_i32(h, HX01_NVS_KEY_SENS, &v) == ESP_OK && v >= 0 && v <= 100) {
        *sens = (int)v;
    }
    if (nvs_get_i32(h, HX01_NVS_KEY_ACT_EN, &v) == ESP_OK) {
        *action_en = (v != 0) ? 1 : 0;
    }
    if (nvs_get_i32(h, HX01_NVS_KEY_NOISE_X10, &v) == ESP_OK && v >= 400 && v <= 12000) {
        *noise_rms = (float)v / 10.0f;
    }
    nvs_close(h);
}

static void nvs_save_i32(const char *key, int32_t val)
{
    nvs_handle_t h;
    if (nvs_open(HX01_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i32(h, key, val);
    nvs_commit(h);
    nvs_close(h);
}

/* ---------- 电池采样（与音频共用 ADC1，仅在音频停止时调用） ---------- */
static int mv_to_percent(int mv)
{
    if (mv <= s_bat_mv_table[0]) return 0;
    if (mv >= s_bat_mv_table[10]) return 100;
    for (int i = 0; i < 10; i++) {
        if (mv >= s_bat_mv_table[i] && mv <= s_bat_mv_table[i + 1]) {
            int span = s_bat_mv_table[i + 1] - s_bat_mv_table[i];
            return i * 10 + (mv - s_bat_mv_table[i]) * 10 / span;
        }
    }
    return 100;
}

static void measure_battery_once(void)
{
    adc_oneshot_unit_handle_t oneshot = NULL;
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    if (adc_oneshot_new_unit(&unit_cfg, &oneshot) != ESP_OK) {
        ESP_LOGW(TAG, "battery oneshot init failed");
        return;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = HX01_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_oneshot_config_channel(oneshot, HX01_BAT_ADC_CHANNEL, &chan_cfg) != ESP_OK) {
        adc_oneshot_del_unit(oneshot);
        return;
    }

    adc_cali_handle_t cali = NULL;
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = HX01_BAT_ADC_CHANNEL,
        .atten = HX01_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    bool has_cali = (adc_cali_create_scheme_curve_fitting(&cali_cfg, &cali) == ESP_OK);

    int sum_raw = 0;
    int valid = 0;
    for (int i = 0; i < 8; i++) {
        int raw = 0;
        if (adc_oneshot_read(oneshot, HX01_BAT_ADC_CHANNEL, &raw) == ESP_OK) {
            sum_raw += raw;
            valid++;
        }
    }

    if (valid > 0) {
        int avg_raw = sum_raw / valid;
        int adc_mv = 0;
        if (has_cali && adc_cali_raw_to_voltage(cali, avg_raw, &adc_mv) == ESP_OK) {
            /* 100k / 100k 分压，实际电池电压 = 2 × ADC 电压 */
            int vbat_mv = adc_mv * 2;
            int pct = mv_to_percent(vbat_mv);
            device_update_property_int("battery", pct);
            ESP_LOGI(TAG, "BAT raw=%d adc=%dmV vbat=%dmV (%d%%)", avg_raw, adc_mv, vbat_mv, pct);
        } else {
            int vbat_mv = (avg_raw * 3100 / 4095) * 2;
            int pct = mv_to_percent(vbat_mv);
            device_update_property_int("battery", pct);
            ESP_LOGW(TAG, "BAT (uncalibrated) raw=%d est=%dmV (%d%%)", avg_raw, vbat_mv, pct);
        }
    }

    if (has_cali && cali) {
        adc_cali_delete_scheme_curve_fitting(cali);
    }
    adc_oneshot_del_unit(oneshot);
}

/* ---------- 音频 ADC1 连续 DMA 启停 ---------- */
static esp_err_t audio_adc_start(void)
{
    if (s_adc_handle) {
        return ESP_OK;
    }
    adc_continuous_handle_cfg_t handle_cfg = {
        .max_store_buf_size = HX01_DMA_BUF_BYTES,
        .conv_frame_size = HX01_DMA_FRAME_BYTES,
    };
    ESP_RETURN_ON_ERROR(adc_continuous_new_handle(&handle_cfg, &s_adc_handle), TAG, "adc new handle failed");

    adc_digi_pattern_config_t pat = {
        .atten = HX01_ADC_ATTEN,
        .channel = HX01_MIC_ADC_CHANNEL,
        .unit = ADC_UNIT_1,
        .bit_width = ADC_BITWIDTH_12,
    };
    adc_continuous_config_t dig_cfg = {
        .sample_freq_hz = HX01_SAMPLE_FREQ_HZ,
        .conv_mode = ADC_CONV_SINGLE_UNIT_1,
        .format = ADC_DIGI_OUTPUT_FORMAT_TYPE2,
        .pattern_num = 1,
        .adc_pattern = &pat,
    };
    esp_err_t err = adc_continuous_config(s_adc_handle, &dig_cfg);
    if (err != ESP_OK) {
        adc_continuous_deinit(s_adc_handle);
        s_adc_handle = NULL;
        return err;
    }
    err = adc_continuous_start(s_adc_handle);
    if (err != ESP_OK) {
        adc_continuous_deinit(s_adc_handle);
        s_adc_handle = NULL;
        return err;
    }
    return ESP_OK;
}

static void audio_adc_stop(void)
{
    if (!s_adc_handle) {
        return;
    }
    adc_continuous_stop(s_adc_handle);
    adc_continuous_deinit(s_adc_handle);
    s_adc_handle = NULL;
}

/* ---------- 音频采集 + 板端 DSP 推理任务 ---------- */
static void hx01_audio_task(void *arg)
{
    (void)arg;
    static uint8_t  dma_buf[HX01_DMA_FRAME_BYTES];
    static uint16_t pcm_buf[HX01_DMA_FRAME_BYTES / sizeof(adc_digi_output_data_t)];

    /* 先在启动 DMA 前测一次开机初始电量 */
    measure_battery_once();

    esp_err_t adc_err = audio_adc_start();
    if (adc_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start audio ADC continuous: %s", esp_err_to_name(adc_err));
        s_audio_start_err = adc_err;
        s_audio_task_handle = NULL;
        if (s_hx01_eg) {
            xEventGroupSetBits(s_hx01_eg, HX01_BIT_AUDIO_FAILED | HX01_BIT_AUDIO_EXITED);
        }
        vTaskDelete(NULL);
        return;
    }

    s_audio_start_err = ESP_OK;
    if (s_hx01_eg) {
        xEventGroupSetBits(s_hx01_eg, HX01_BIT_AUDIO_READY);
    }

    ESP_LOGI(TAG, "hx01_audio_task started (16kHz MIC_ADC=IO4, noise=%.1f, sens=%d)",
             s_dsp.noise_rms, s_dsp.sensitivity);

    int64_t dsp_us_sum = 0;
    int64_t dsp_us_peak = 0;
    uint32_t dsp_frames = 0;

    while (s_running) {
        /* 同步灵敏度修改 */
        if (s_sens_dirty) {
            s_sens_dirty = false;
            hx01_dsp_set_sensitivity(&s_dsp, s_pending_sensitivity);
        }
        /* 同步底噪校准请求 */
        if (s_cal_start_req) {
            s_cal_start_req = false;
            hx01_dsp_start_calibration(&s_dsp, HX01_CAL_FRAMES);
            ESP_LOGI(TAG, "Noise calibration started (%d frames = 2.0s)", HX01_CAL_FRAMES);
        }
        /* 每 30 秒在帧间隙短停 2ms 测一次电池电压 */
        if (s_bat_sample_req) {
            s_bat_sample_req = false;
            audio_adc_stop();
            measure_battery_once();
            if (dsp_frames > 0) {
                ESP_LOGI(TAG, "DSP perf: avg=%lldus/frame peak=%lldus (%lu frames)",
                         dsp_us_sum / (int64_t)dsp_frames, dsp_us_peak, (unsigned long)dsp_frames);
                dsp_us_sum = 0;
                dsp_us_peak = 0;
                dsp_frames = 0;
            }
            if (s_running && audio_adc_start() != ESP_OK) {
                ESP_LOGE(TAG, "Failed to restart audio ADC after battery sample");
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
        }

        uint32_t out_len = 0;
        esp_err_t ret = adc_continuous_read(s_adc_handle, dma_buf, sizeof(dma_buf), &out_len, 100);
        if (ret == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (ret != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        size_t n = 0;
        for (uint32_t i = 0; i + sizeof(adc_digi_output_data_t) <= out_len; i += sizeof(adc_digi_output_data_t)) {
            const adc_digi_output_data_t *p = (const adc_digi_output_data_t *)&dma_buf[i];
            if (p->type2.unit == 0 && p->type2.channel == HX01_MIC_ADC_CHANNEL) {
                pcm_buf[n++] = (uint16_t)p->type2.data;
            }
        }

        if (n == 0) {
            continue;
        }

        hx01_dsp_result_t res;
        int64_t t0 = esp_timer_get_time();
        if (hx01_dsp_feed(&s_dsp, pcm_buf, n, &res)) {
            int64_t elapsed_us = esp_timer_get_time() - t0;
            dsp_us_sum += elapsed_us;
            if (elapsed_us > dsp_us_peak) dsp_us_peak = elapsed_us;
            dsp_frames++;
            if (dsp_frames % 40 == 0 && s_dsp.sensitivity >= 70) {
                ESP_LOGI(TAG, "HX01 window: active=%d breath=%d frames=%u",
                         __builtin_popcount(s_dsp.active_bins),
                         __builtin_popcount(s_dsp.breath_bins),
                         (unsigned)s_dsp.active_frames);
            }
            portENTER_CRITICAL(&s_state_mux);
            s_shared_state = res.breath_state;
            s_shared_intensity = res.breath_intensity;
            if (res.state_changed) {
                if (s_shared_edge_count < HX01_EDGE_QUEUE_CAP) {
                    s_shared_edges[s_shared_edge_count++] = (uint8_t)res.breath_state;
                } else {
                    s_shared_edges[HX01_EDGE_QUEUE_CAP - 1] = (uint8_t)res.breath_state;
                }
            }
            if (res.cal_just_done) {
                s_shared_cal_done = true;
                s_shared_noise_rms = s_dsp.noise_rms;
            }
            portEXIT_CRITICAL(&s_state_mux);
        }
    }

    audio_adc_stop();
    s_audio_task_handle = NULL;
    if (s_hx01_eg) {
        xEventGroupSetBits(s_hx01_eg, HX01_BIT_AUDIO_EXITED);
    }
    vTaskDelete(NULL);
}

/* ---------- 上报与动作发送辅助 ---------- */
static void publish_action(const char *action_name)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "method", "action");
    cJSON_AddStringToObject(root, "action", action_name);
    device_publish_event(root);
}

static void publish_breath_update(int state, int intensity, int btn)
{
    device_update_property_int("breath_state", state);
    device_update_property_int("breath_intensity", intensity);

    if (g_device_mode == MODE_BLE && !device_serial_debug_is_active()) {
        return;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "method", "update");
    cJSON_AddNumberToObject(root, "breath_state", state);
    cJSON_AddNumberToObject(root, "breath_intensity", intensity);
    cJSON_AddNumberToObject(root, "button0", btn);
    device_publish_message(root);
}

static bool poll_button(uint64_t ts_ms)
{
    int raw = gpio_get_level(HX01_KEY_GPIO);
    if (raw != s_last_raw_btn) {
        s_last_raw_btn = raw;
        s_btn_change_ms = ts_ms;
    }
    if (raw == s_stable_btn || ts_ms - s_btn_change_ms < HX01_KEY_DEBOUNCE_MS) {
        return false;
    }
    s_stable_btn = raw;
    int pressed = (raw == 0) ? 1 : 0;
    device_update_property_int("button0", pressed);
    if (pressed) {
        publish_action("key_clicked");
    }
    return true;
}

/* ---------- 上报、按键、电池调度任务 ---------- */
static void hx01_report_task(void *arg)
{
    (void)arg;
    uint64_t last_report_ms = 0;
    uint64_t last_active_ms = now_ms();
    uint64_t last_bat_ms = now_ms();
    bool idle_suppressed = false;
    int last_reported_state = HX01_BREATH_NONE;

    while (s_running) {
        uint64_t ts = now_ms();
        bool force_report = poll_button(ts);

        int state = 0;
        int intensity = 0;
        uint8_t edges[HX01_EDGE_QUEUE_CAP];
        int edge_count = 0;
        bool cal_done = false;
        float noise_rms = 0.0f;

        portENTER_CRITICAL(&s_state_mux);
        state = s_shared_state;
        intensity = s_shared_intensity;
        edge_count = s_shared_edge_count;
        if (edge_count > 0) {
            memcpy(edges, s_shared_edges, (size_t)edge_count);
            s_shared_edge_count = 0;
        }
        cal_done = s_shared_cal_done;
        s_shared_cal_done = false;
        noise_rms = s_shared_noise_rms;
        portEXIT_CRITICAL(&s_state_mux);

        if (cal_done) {
            int32_t x10 = (int32_t)(noise_rms * 10.0f + 0.5f);
            nvs_save_i32(HX01_NVS_KEY_NOISE_X10, x10);
            ESP_LOGI(TAG, "Noise calibration done: noise_rms=%.1f (saved to NVS)", noise_rms);
        }

        if (state != HX01_BREATH_NONE || intensity > 0 || edge_count > 0) {
            last_active_ms = ts;
            if (idle_suppressed) {
                idle_suppressed = false;
                force_report = true;
            }
        }

        if (edge_count > 0) {
            force_report = true;
            for (int i = 0; i < edge_count; i++) {
                int edge_state = (int)edges[i];
                if (edge_state == last_reported_state) {
                    continue;
                }
                last_reported_state = edge_state;
                if (breath_action_en_property.value.int_value != 0) {
                    publish_action(edge_state == HX01_BREATH_ACTIVE ? "breath_start" : "breath_stop");
                }
            }
        }
        if (state != last_reported_state) {
            force_report = true;
            last_reported_state = state;
            if (breath_action_en_property.value.int_value != 0) {
                publish_action(state == HX01_BREATH_ACTIVE ? "breath_start" : "breath_stop");
            }
        }

        int delay_ms = report_delay_ms_property.value.int_value;
        if (delay_ms < 50) delay_ms = 50;
        if (delay_ms > 10000) delay_ms = 10000;

        bool periodic_due = (!idle_suppressed) && (ts - last_report_ms >= (uint64_t)delay_ms);

        if (force_report || periodic_due) {
            publish_breath_update(state, intensity, button0_property.value.int_value);
            last_report_ms = ts;

            /* 连续静默超过 3 秒且已上报过 (0, 0) 后，暂停周期 update 节能 */
            if (state == HX01_BREATH_NONE && intensity == 0 &&
                (ts - last_active_ms >= HX01_IDLE_SUPPRESS_MS)) {
                idle_suppressed = true;
            }
        }

        if (ts - last_bat_ms >= HX01_BAT_PERIOD_MS) {
            last_bat_ms = ts;
            s_bat_sample_req = true;
        }

        vTaskDelay(pdMS_TO_TICKS(HX01_REPORT_POLL_MS));
    }

    s_report_task_handle = NULL;
    if (s_hx01_eg) {
        xEventGroupSetBits(s_hx01_eg, HX01_BIT_REPORT_EXITED);
    }
    vTaskDelete(NULL);
}

/* ---------- base_device 回调接口 ---------- */
static void init_int_prop(device_property_t *p, const char *name, bool writeable, int val, int min_v, int max_v)
{
    memset(p, 0, sizeof(*p));
    p->readable = true;
    p->writeable = writeable;
    p->min = min_v;
    p->max = max_v;
    p->value_type = PROPERTY_TYPE_INT;
    p->value.int_value = val;
    strncpy(p->name, name, PROPERTY_NAME_MAX - 1);
}

void on_device_init(void)
{
    float noise_rms = 245.0f;
    int sens = 50;
    int action_en = 0;
    nvs_load_params(&noise_rms, &sens, &action_en);

    init_int_prop(&report_delay_ms_property,  "report_delay_ms",  true,  200, 50, 10000);
    init_int_prop(&breath_state_property,     "breath_state",     false, 0,   0,  1);
    init_int_prop(&breath_intensity_property, "breath_intensity", false, 0,   0,  100);
    init_int_prop(&sensitivity_property,      "sensitivity",      true,  sens, 0, 100);
    init_int_prop(&breath_action_en_property, "breath_action_en", true,  action_en, 0, 1);
    init_int_prop(&button0_property,          "button0",          false, 0,   0,  1);

    s_pending_sensitivity = sens;
    hx01_dsp_init(&s_dsp, noise_rms, sens);

    gpio_config_t key_cfg = {
        .pin_bit_mask = (1ULL << HX01_KEY_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&key_cfg);
    s_last_raw_btn = gpio_get_level(HX01_KEY_GPIO);
    s_stable_btn = s_last_raw_btn;
    button0_property.value.int_value = (s_stable_btn == 0) ? 1 : 0;

    ESP_LOGI(TAG, "HX01 initialized (sens=%d, action_en=%d, noise_rms=%.1f)", sens, action_en, noise_rms);
}

esp_err_t on_device_first_ready(void)
{
    hx01_ensure_eg();

    // Ensure no leftover tasks from an aborted attempt are still running before starting.
    if (s_audio_task_handle != NULL || s_report_task_handle != NULL) {
        s_running = false;
        EventBits_t wait_mask = 0;
        if (s_audio_task_handle != NULL) {
            wait_mask |= HX01_BIT_AUDIO_EXITED;
        }
        if (s_report_task_handle != NULL) {
            wait_mask |= HX01_BIT_REPORT_EXITED;
        }
        if (wait_mask != 0) {
            (void)xEventGroupWaitBits(s_hx01_eg, wait_mask, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000));
        }
        if (s_audio_task_handle != NULL || s_report_task_handle != NULL) {
            ESP_LOGE(TAG, "Previous HX01 tasks have not exited; refusing retry");
            return ESP_ERR_INVALID_STATE;
        }
    }

    xEventGroupClearBits(s_hx01_eg,
                         HX01_BIT_AUDIO_READY | HX01_BIT_AUDIO_FAILED |
                         HX01_BIT_AUDIO_EXITED | HX01_BIT_REPORT_EXITED);
    s_audio_start_err = ESP_OK;
    s_running = true;

    BaseType_t r1 = xTaskCreate(hx01_audio_task, "hx01_audio_task", 6144, NULL, 12, &s_audio_task_handle);
    if (r1 != pdPASS) {
        ESP_LOGE(TAG, "Failed to create hx01_audio_task");
        s_running = false;
        s_audio_task_handle = NULL;
        return ESP_ERR_NO_MEM;
    }

    // Wait for audio task to confirm continuous ADC startup before proceeding.
    EventBits_t start_bits = xEventGroupWaitBits(
        s_hx01_eg,
        HX01_BIT_AUDIO_READY | HX01_BIT_AUDIO_FAILED,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(3000));
    if ((start_bits & HX01_BIT_AUDIO_READY) == 0) {
        s_running = false;
        (void)xEventGroupWaitBits(s_hx01_eg, HX01_BIT_AUDIO_EXITED, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000));
        esp_err_t ret_err = (start_bits & HX01_BIT_AUDIO_FAILED) ? s_audio_start_err : ESP_ERR_TIMEOUT;
        if (ret_err == ESP_OK) {
            ret_err = ESP_FAIL;
        }
        ESP_LOGE(TAG, "hx01_audio_task startup failed: %s", esp_err_to_name(ret_err));
        return ret_err;
    }

    BaseType_t r2 = xTaskCreate(hx01_report_task, "hx01_report_task", 4096, NULL, 10, &s_report_task_handle);
    if (r2 != pdPASS) {
        ESP_LOGE(TAG, "Failed to create hx01_report_task");
        s_running = false;
        s_report_task_handle = NULL;
        EventBits_t exit_bits = xEventGroupWaitBits(
            s_hx01_eg, HX01_BIT_AUDIO_EXITED, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000));
        if ((exit_bits & HX01_BIT_AUDIO_EXITED) == 0) {
            ESP_LOGE(TAG, "Timed out waiting for hx01_audio_task to exit after report task creation failed");
        }
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

void on_set_property(char *property_name, cJSON *property_value, int msg_id)
{
    (void)msg_id;
    if (!property_name || !property_value || !cJSON_IsNumber(property_value)) {
        return;
    }
    int v = property_value->valueint;

    if (strcmp(property_name, "report_delay_ms") == 0) {
        if (v < 50) v = 50;
        if (v > 10000) v = 10000;
        device_update_property_int("report_delay_ms", v);
    } else if (strcmp(property_name, "sensitivity") == 0) {
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        device_update_property_int("sensitivity", v);
        s_pending_sensitivity = v;
        s_sens_dirty = true;
        nvs_save_i32(HX01_NVS_KEY_SENS, v);
    } else if (strcmp(property_name, "breath_action_en") == 0) {
        int en = (v != 0) ? 1 : 0;
        device_update_property_int("breath_action_en", en);
        nvs_save_i32(HX01_NVS_KEY_ACT_EN, en);
    }
}

void on_action(cJSON *root)
{
    cJSON *action = cJSON_GetObjectItem(root, "action");
    if (!cJSON_IsString(action)) {
        return;
    }
    if (strcmp(action->valuestring, "calibrate_noise") == 0) {
        s_cal_start_req = true;
    }
}

void on_mqtt_msg_process(char *topic, cJSON *root)
{
    (void)topic;
    (void)root;
}

void on_device_before_sleep(void)
{
    s_running = false;
    vTaskDelay(pdMS_TO_TICKS(120));
    audio_adc_stop();
    gpio_set_level(HX01_LED_GPIO, 1); /* 蓝灯低电平点亮，拉高熄灭 */
}
