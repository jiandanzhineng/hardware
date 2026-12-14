#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <math.h>

#include "sdkconfig.h"
#include "base_device.h"
#include "device_common.h"
#include "sk02_release.h"
#include "ota_update.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if !CONFIG_GPTIMER_ISR_IRAM_SAFE || !CONFIG_GPIO_CTRL_FUNC_IN_IRAM || !CONFIG_GPTIMER_CTRL_FUNC_IN_IRAM
#error "SK02 lock cutoff requires GPTimer and GPIO IRAM safety options (use sdkconfig.defaults.sk02)"
#endif

static const char *TAG = "SK02";

/* SK02 control board V1.0 pins (ESP32-C3FH4) */
#define SK02_HOLD_GPIO          GPIO_NUM_1
#define SK02_POWER_KEY_GPIO     GPIO_NUM_2
#define SK02_LOCK_GPIO          GPIO_NUM_3
#define SK02_KEY1_GPIO          GPIO_NUM_8   /* K3 -> button0 */
#define SK02_KEY2_GPIO          GPIO_NUM_10  /* K4 -> button1 */
#define SK02_POWER_KEY_CHANNEL  ADC_CHANNEL_2

/* V1.0 PMOS gate interface: active LOW */
#define SK02_LOCK_ON            0
#define SK02_LOCK_OFF           1

/* Pulse & safety timing */
#define SK02_UNLOCK_PULSE_MS    500U
#define SK02_LOCK_COOLDOWN_US   3000000ULL   /* 3s cooldown */
#define SK02_CUTOFF_MARGIN_US   2000ULL
#define SK02_DEBOUNCE_US        30000LL      /* 30ms key debounce */
#define SK02_POWEROFF_HOLD_US   3000000LL    /* K5 hold >= 3s to power off */
#define SK02_POLL_PERIOD_MS     20U
#define SK02_LOCK_TTL_DEFAULT_S 600          /* Default 10 min lock lease */
#define SK02_LOCK_TTL_MAX_S     86400        /* Max 24 h lock lease */
#define SK02_LOCK_TTL_CHECK_US  250000LL

/* Properties */
device_property_t open_property;
device_property_t lock_ttl_property;
static device_property_t game_guard_property = {
    .name = "game_guard", .readable = true, .writeable = true,
    .value_type = PROPERTY_TYPE_INT, .min = 0, .max = 2,
};
device_property_t button0_property;
device_property_t button1_property;
extern device_property_t device_type_property;
extern device_property_t sleep_time_property;
extern device_property_t battery_property;

device_property_t *device_properties[] = {
    &device_type_property,
    &open_property,
    &button0_property,
    &button1_property,
    &sleep_time_property,
    &battery_property,
    &lock_ttl_property,
    &game_guard_property,
};
DEVICE_PROPERTIES_NUM_DEFINE(device_properties);

/* Hardware-timed lock pulse state (IRAM-safe cutoff) */
static DRAM_ATTR gptimer_handle_t s_lock_timer = NULL;
static DRAM_ATTR portMUX_TYPE s_lock_mux = portMUX_INITIALIZER_UNLOCKED;
static DRAM_ATTR bool s_lock_enabled = false;
static DRAM_ATTR bool s_lock_active = false;
static DRAM_ATTR bool s_lock_fault = false;
static DRAM_ATTR uint64_t s_next_allowed_us = 0;

/* Power key ADC */
static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_adc_cali = NULL;
static bool s_adc_ready = false;
static bool s_shutdown_requested = false;

/* Lock lease (auto-unlock countdown while open == 0) */
static SemaphoreHandle_t s_ttl_mutex = NULL;
static bool s_ctrl_task_ready = false;
static int64_t s_lock_deadline_us = 0;
static int s_lock_last_ttl_s = SK02_LOCK_TTL_DEFAULT_S;
/* The game watchdog never inhibits the local release buttons. */
static bool s_game_guard = false;
static bool s_release_pending = false;
static int64_t s_retry_after_us = 0;

typedef struct {
    bool stable;
    bool candidate;
    int64_t since_us;
} sk02_debounce_t;

static bool IRAM_ATTR sk02_lock_cutoff_isr(gptimer_handle_t t,
                                           const gptimer_alarm_event_data_t *event,
                                           void *arg)
{
    (void)arg;
    portENTER_CRITICAL_ISR(&s_lock_mux);
    if (gpio_set_level(SK02_LOCK_GPIO, SK02_LOCK_OFF) != ESP_OK) {
        s_lock_fault = true;
    }
    uint64_t now = event ? event->count_value : 0;
    if (gptimer_get_raw_count(t, &now) != ESP_OK) {
        s_lock_fault = true;
    }
    if (s_lock_active) {
        s_next_allowed_us = now + SK02_LOCK_COOLDOWN_US;
    }
    s_lock_active = false;
    portEXIT_CRITICAL_ISR(&s_lock_mux);
    return false;
}

static void sk02_lock_off(void)
{
    portENTER_CRITICAL(&s_lock_mux);
    if (gpio_set_level(SK02_LOCK_GPIO, SK02_LOCK_OFF) != ESP_OK) {
        s_lock_fault = true;
    }
    if (s_lock_active) {
        uint64_t now = 0;
        if (s_lock_timer && gptimer_get_raw_count(s_lock_timer, &now) == ESP_OK) {
            s_next_allowed_us = now + SK02_LOCK_COOLDOWN_US;
        } else {
            s_lock_fault = true;
        }
    }
    s_lock_active = false;
    portEXIT_CRITICAL(&s_lock_mux);
}

static esp_err_t sk02_lock_init(void)
{
    /* Preload OFF before output-enable to avoid any startup glitch. */
    esp_err_t err = gpio_set_level(SK02_LOCK_GPIO, SK02_LOCK_OFF);
    if (err != ESP_OK) {
        return err;
    }
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << SK02_LOCK_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if ((err = gpio_config(&io)) != ESP_OK) {
        return err;
    }

    gptimer_config_t cfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,
        .intr_priority = 3,
    };
    gptimer_event_callbacks_t cb = {.on_alarm = sk02_lock_cutoff_isr};
    if ((err = gptimer_new_timer(&cfg, &s_lock_timer)) != ESP_OK ||
        (err = gptimer_register_event_callbacks(s_lock_timer, &cb, NULL)) != ESP_OK ||
        (err = gptimer_enable(s_lock_timer)) != ESP_OK ||
        (err = gptimer_start(s_lock_timer)) != ESP_OK) {
        s_lock_fault = true;
        return err;
    }
    s_lock_enabled = true;
    s_next_allowed_us = 0;
    esp_register_shutdown_handler(sk02_lock_off);
    return ESP_OK;
}

static esp_err_t sk02_lock_pulse(uint32_t ms, const char *source)
{
    if (s_shutdown_requested || ms < 20U || ms > 1000U) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t remain_ms = 0;
    esp_err_t err = ESP_ERR_INVALID_STATE;

    portENTER_CRITICAL(&s_lock_mux);
    uint64_t now = 0;
    if (!s_lock_enabled || s_lock_fault || s_lock_active) {
        goto done;
    }
    if ((err = gptimer_get_raw_count(s_lock_timer, &now)) != ESP_OK) {
        goto fault;
    }
    if (now < s_next_allowed_us) {
        remain_ms = (uint32_t)((s_next_allowed_us - now + 999ULL) / 1000ULL);
        err = ESP_ERR_INVALID_STATE;
        goto done;
    }

    gptimer_alarm_config_t alarm = {
        .alarm_count = now + (uint64_t)ms * 1000ULL - SK02_CUTOFF_MARGIN_US,
        .flags.auto_reload_on_alarm = false,
    };
    /* Arm hardware cutoff timer BEFORE energizing coil. */
    if ((err = gptimer_set_alarm_action(s_lock_timer, &alarm)) != ESP_OK) {
        goto fault;
    }
    if ((err = gpio_set_level(SK02_LOCK_GPIO, SK02_LOCK_ON)) != ESP_OK) {
        goto fault;
    }
    s_lock_active = true;
    err = ESP_OK;
    goto done;

fault:
    gpio_set_level(SK02_LOCK_GPIO, SK02_LOCK_OFF);
    s_lock_fault = true;
done:
    portEXIT_CRITICAL(&s_lock_mux);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Unlock pulse triggered (source=%s, ms=%" PRIu32 ")", source, ms);
    } else if (remain_ms > 0) {
        ESP_LOGW(TAG, "Unlock pulse rejected (source=%s): cooldown %" PRIu32 "ms remaining", source, remain_ms);
    } else {
        ESP_LOGW(TAG, "Unlock pulse rejected (source=%s, err=%s)", source, esp_err_to_name(err));
    }
    return err;
}

static void sk02_power_hold_init(void)
{
    /* Match verified SK02 V1.0 power-hold circuit (open-drain + internal pull-up). */
    ESP_ERROR_CHECK(gpio_set_level(SK02_HOLD_GPIO, 1));
    gpio_config_t hold = {
        .pin_bit_mask = 1ULL << SK02_HOLD_GPIO,
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&hold));
}

static void sk02_poweroff(void)
{
    sk02_lock_off();
    s_shutdown_requested = true;
    device_led_force_off();
    ESP_LOGI(TAG, "K5 long-press poweroff: dropping PWR_HOLD");
    gpio_set_level(SK02_HOLD_GPIO, 0);
}

static void sk02_power_key_adc_init(void)
{
    adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    if (adc_oneshot_new_unit(&unit, &s_adc_handle) != ESP_OK) {
        ESP_LOGW(TAG, "ADC1 init failed; K5 power-off disabled");
        return;
    }
    const adc_oneshot_chan_cfg_t cfg = {
        .bitwidth = ADC_BITWIDTH_12,
        .atten = ADC_ATTEN_DB_12,
    };
    if (adc_oneshot_config_channel(s_adc_handle, SK02_POWER_KEY_CHANNEL, &cfg) != ESP_OK) {
        ESP_LOGW(TAG, "ADC1 ch2 config failed; K5 power-off disabled");
        return;
    }
    adc_cali_curve_fitting_config_t cal = {
        .unit_id = ADC_UNIT_1,
        .chan = SK02_POWER_KEY_CHANNEL,
        .atten = cfg.atten,
        .bitwidth = cfg.bitwidth,
    };
    if (adc_cali_create_scheme_curve_fitting(&cal, &s_adc_cali) != ESP_OK) {
        s_adc_cali = NULL;
    }
    s_adc_ready = true;
}

static bool sk02_read_power_key_mv(int *out_mv)
{
    if (!s_adc_ready || !out_mv) {
        return false;
    }
    int val = 0;
    int total = 0;
    if (adc_oneshot_read(s_adc_handle, SK02_POWER_KEY_CHANNEL, &val) != ESP_OK) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        if (adc_oneshot_read(s_adc_handle, SK02_POWER_KEY_CHANNEL, &val) != ESP_OK) {
            return false;
        }
        total += val;
    }
    int raw = (total + 4) / 8;
    int mv = 0;
    if (s_adc_cali && adc_cali_raw_to_voltage(s_adc_cali, raw, &mv) == ESP_OK) {
        *out_mv = mv;
    } else {
        *out_mv = (raw * 3300) / 4095;
    }
    return true;
}

static bool sk02_debounce_update(sk02_debounce_t *key, bool pressed, int64_t now_us)
{
    if (pressed != key->candidate) {
        key->candidate = pressed;
        key->since_us = now_us;
    }
    if (key->candidate != key->stable && (now_us - key->since_us) >= SK02_DEBOUNCE_US) {
        key->stable = key->candidate;
        return true;
    }
    return false;
}

static void sk02_publish_key_clicked(const char *action_name)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "method", "action");
    cJSON_AddStringToObject(root, "action", action_name);
    device_publish_event(root);
}

/* Called under s_ttl_mutex. Never wait for a transport acknowledgement to release. */
static void sk02_release_locked(int64_t now, const char *source)
{
    const bool automatic = s_lock_deadline_us > 0;
    s_game_guard = false;
    s_lock_deadline_us = 0;
    s_lock_last_ttl_s = SK02_LOCK_TTL_DEFAULT_S;
    open_property.value.int_value = 1;
    game_guard_property.value.int_value = 0;
    lock_ttl_property.value.int_value = 0;
    const bool sent = !device_is_ota_output_locked() &&
                      sk02_lock_pulse(SK02_UNLOCK_PULSE_MS, source) == ESP_OK;
    if (sent) {
        s_release_pending = false;
    } else if (automatic && !s_release_pending) {
        s_release_pending = true;
        s_retry_after_us = now + SK02_LOCK_COOLDOWN_US + SK02_UNLOCK_PULSE_MS * 1000LL;
    }
    device_update_property_int("open", 1);
    device_update_property_int("game_guard", 0);
    device_update_property_int("lock_ttl", 0);
}

bool sk02_release_busy(void)
{
    if (!s_ttl_mutex) return true;
    xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
    portENTER_CRITICAL(&s_lock_mux);
    const bool busy = s_lock_deadline_us > 0 || s_release_pending || s_lock_active;
    portEXIT_CRITICAL(&s_lock_mux);
    xSemaphoreGive(s_ttl_mutex);
    return busy;
}

static void sk02_handle_button_event(int idx, bool pressed)
{
    const char *prop_name = (idx == 0) ? "button0" : "button1";
    const char *click_action = (idx == 0) ? "key0_clicked" : "key1_clicked";
    const char *key_label = (idx == 0) ? "K3" : "K4";

    if (pressed) {
        xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
        if (open_property.value.int_value != 0 || s_game_guard) {
            sk02_release_locked(esp_timer_get_time(), key_label);
        }
        xSemaphoreGive(s_ttl_mutex);
        sk02_publish_key_clicked(click_action);
    }
    device_update_property_int(prop_name, pressed ? 1 : 0);
    get_property((char *)prop_name, 0);
}

static int sk02_calc_remain_ttl_locked(int64_t now_us)
{
    if (s_lock_deadline_us <= 0) {
        return 0;
    }
    int64_t remain_us = s_lock_deadline_us - now_us;
    if (remain_us <= 0) {
        return 0;
    }
    int remain_s = (int)((remain_us + 999999LL) / 1000000LL);
    return (remain_s < 1) ? 1 : remain_s;
}

static void sk02_check_lock_ttl(int64_t now_us)
{
    bool expired = false;

    if (s_ttl_mutex) {
        xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
    }
    if (s_release_pending && now_us >= s_retry_after_us && !device_is_ota_output_locked()) {
        s_release_pending = false;
        if (sk02_lock_pulse(SK02_UNLOCK_PULSE_MS, "release_retry") != ESP_OK) {
            ESP_LOGE(TAG, "Automatic release attempt failed; physical state unknown");
        }
    }
    if (s_lock_deadline_us > 0) {
        if (now_us >= s_lock_deadline_us) {
            sk02_release_locked(now_us, "ttl_expired");
            expired = true;
        } else {
            int remain_s = sk02_calc_remain_ttl_locked(now_us);
            if (remain_s != lock_ttl_property.value.int_value) {
                device_update_property_int("lock_ttl", remain_s);
            }
        }
    } else if (open_property.value.int_value != 0) {
        s_lock_deadline_us = 0;
        if (lock_ttl_property.value.int_value != 0) {
            device_update_property_int("lock_ttl", 0);
        }
    }
    if (s_ttl_mutex) {
        xSemaphoreGive(s_ttl_mutex);
    }

    if (expired) {
        ESP_LOGI(TAG, "Lease expired: requested release");
        get_property("open", 0);
        get_property("lock_ttl", 0);
    }
}

static void sk02_control_task(void *arg)
{
    (void)arg;
    sk02_debounce_t key_db[2] = {0};
    sk02_debounce_t power_db = {0};
    bool power_hysteresis = false;
    bool power_key_released = false;
    bool power_locked_logged = false;
    int64_t power_pressed_us = 0;
    int64_t last_ttl_check_us = esp_timer_get_time();

    while (1) {
        int64_t now = esp_timer_get_time();

        if (!s_shutdown_requested) {
            if ((now - last_ttl_check_us) >= SK02_LOCK_TTL_CHECK_US) {
                last_ttl_check_us = now;
                sk02_check_lock_ttl(now);
            }

            /* K3 (button0) & K4 (button1), active LOW */
            bool k3_pressed = (gpio_get_level(SK02_KEY1_GPIO) == 0);
            bool k4_pressed = (gpio_get_level(SK02_KEY2_GPIO) == 0);

            if (sk02_debounce_update(&key_db[0], k3_pressed, now)) {
                sk02_handle_button_event(0, key_db[0].stable);
            }
            if (sk02_debounce_update(&key_db[1], k4_pressed, now)) {
                sk02_handle_button_event(1, key_db[1].stable);
            }

            /* K5 power key via ADC hysteresis (400mV / 800mV) */
            int key_mv = 0;
            if (sk02_read_power_key_mv(&key_mv)) {
                power_hysteresis = (key_mv >= (power_hysteresis ? 400 : 800));
                sk02_debounce_update(&power_db, power_hysteresis, now);

                if (!power_db.stable && !power_hysteresis) {
                    power_key_released = true;
                    power_pressed_us = 0;
                    power_locked_logged = false;
                } else if (power_db.stable && power_key_released) {
                    if (open_property.value.int_value == 0) {
                        /* Locked state forbids software power-off via K5 */
                        power_pressed_us = 0;
                        if (!power_locked_logged) {
                            ESP_LOGI(TAG, "K5 held while locked (open=0): poweroff blocked");
                            power_locked_logged = true;
                        }
                    } else {
                        if (power_pressed_us == 0) {
                            power_pressed_us = now;
                        }
                        if ((now - power_pressed_us) >= SK02_POWEROFF_HOLD_US) {
                            sk02_poweroff();
                        }
                    }
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(SK02_POLL_PERIOD_MS));
    }
}

void on_mqtt_msg_process(char *topic, cJSON *root)
{
    (void)topic;
    (void)root;
}

void on_set_property(char *property_name, cJSON *property_value, int msg_id)
{
    (void)msg_id;
    ESP_LOGI(TAG, "on_set_property property_name:%s", property_name);
    int64_t now = esp_timer_get_time();

    if (strcmp(property_name, "game_guard") == 0) {
        if (!s_ctrl_task_ready) return;
        xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
        now = esp_timer_get_time();
        const sk02_guard_decision_t decision = sk02_guard_decide(
            property_value->valuedouble, now, s_lock_deadline_us, s_game_guard, s_release_pending);
        if (decision == SK02_RELEASE) {
            sk02_release_locked(now, "game_end");
        } else if (decision == SK02_MONITOR && !ota_is_in_progress()) {
            s_game_guard = true;
            s_lock_deadline_us = now + SK02_GAME_TTL_S * 1000000LL;
            device_update_property_int("lock_ttl", SK02_GAME_TTL_S);
        }
        game_guard_property.value.int_value = s_game_guard ? 1 : 0;
        xSemaphoreGive(s_ttl_mutex);
    } else if (strcmp(property_name, "open") == 0) {
        int unlocked = (property_value->valueint != 0) ? 1 : 0;
        int active_ttl = 0;
        bool lock_rejected = false;

        if (s_ttl_mutex) {
            xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
        }
        if (unlocked) {
            sk02_release_locked(now, "set_open");
        } else if (s_game_guard || s_release_pending || ota_is_in_progress()) {
            open_property.value.int_value = 1;
            lock_rejected = true;
        } else if (!s_ctrl_task_ready) {
            s_lock_deadline_us = 0;
            device_update_property_int("open", 1);
            device_update_property_int("lock_ttl", 0);
            lock_rejected = true;
        } else {
            active_ttl = (s_lock_last_ttl_s > 0) ? s_lock_last_ttl_s : SK02_LOCK_TTL_DEFAULT_S;
            s_lock_deadline_us = now + (int64_t)active_ttl * 1000000LL;
            open_property.value.int_value = 0;
            device_update_property_int("lock_ttl", active_ttl);
        }
        if (s_ttl_mutex) {
            xSemaphoreGive(s_ttl_mutex);
        }

        if (lock_rejected) {
            ESP_LOGW(TAG, "Refusing lock: release protection active or control task unavailable");
            get_property("open", 0);
            get_property("lock_ttl", 0);
        } else if (!unlocked) {
            ESP_LOGI(TAG, "Locked (open=0) with lease %ds", active_ttl);
        }
    } else if (strcmp(property_name, "lock_ttl") == 0) {
        double raw_val = property_value->valuedouble;
        bool invalid = (!isfinite(raw_val) || raw_val < 0.0 ||
                        raw_val > (double)SK02_LOCK_TTL_MAX_S ||
                        fabs(raw_val - floor(raw_val)) > 1e-6);
        if (invalid) {
            if (s_ttl_mutex) {
                xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
            }
            int current_remain = sk02_calc_remain_ttl_locked(now);
            device_update_property_int("lock_ttl", current_remain);
            if (s_ttl_mutex) {
                xSemaphoreGive(s_ttl_mutex);
            }
            ESP_LOGW(TAG, "Ignoring invalid lock_ttl value: %f", raw_val);
            return;
        }

        int ttl = (int)raw_val;
        bool unlocked_by_zero = false;
        bool is_locked = false;

        if (s_ttl_mutex) {
            xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
        }
        is_locked = (open_property.value.int_value == 0);
        if (s_game_guard || (s_lock_deadline_us > 0 && now >= s_lock_deadline_us)) {
            if (ttl == 0 || now >= s_lock_deadline_us) sk02_release_locked(now, "ttl_end");
            else device_update_property_int("lock_ttl", sk02_calc_remain_ttl_locked(now));
            xSemaphoreGive(s_ttl_mutex);
            return;
        } else if (ttl > 0) {
            s_lock_last_ttl_s = ttl;
            if (is_locked) {
                s_lock_deadline_us = now + (int64_t)ttl * 1000000LL;
                lock_ttl_property.value.int_value = ttl;
            } else {
                s_lock_deadline_us = 0;
                lock_ttl_property.value.int_value = 0;
            }
        } else {
            s_lock_deadline_us = 0;
            s_lock_last_ttl_s = SK02_LOCK_TTL_DEFAULT_S;
            lock_ttl_property.value.int_value = 0;
            if (is_locked) {
                device_update_property_int("open", 1);
                device_update_property_int("lock_ttl", 0);
                unlocked_by_zero = true;
            }
        }
        if (s_ttl_mutex) {
            xSemaphoreGive(s_ttl_mutex);
        }

        if (unlocked_by_zero) {
            ESP_LOGI(TAG, "lock_ttl=0 while locked: switching to unlocked (open=1, no pulse)");
            get_property("open", 0);
            get_property("lock_ttl", 0);
        } else if (ttl > 0 && is_locked) {
            ESP_LOGI(TAG, "Lock lease refreshed: %ds", ttl);
        } else if (ttl > 0) {
            ESP_LOGI(TAG, "Lock lease preconfigured for next lock: %ds", ttl);
        }
    }
}

void on_action(cJSON *root)
{
    cJSON *action = cJSON_GetObjectItem(root, "action");
    if (!cJSON_IsString(action)) {
        return;
    }
    if (strcmp(action->valuestring, "unlock") == 0) {
        if (!s_ttl_mutex) return;
        xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
        sk02_release_locked(esp_timer_get_time(), "action_unlock");
        xSemaphoreGive(s_ttl_mutex);
    }
}

void on_device_init(void)
{
    ESP_LOGI(TAG, "on_device_init property num:%d", device_properties_num);

    /* Ensure lock output is safely OFF and PWR_HOLD is latched immediately. */
    ESP_ERROR_CHECK(sk02_lock_init());
    sk02_power_hold_init();

    /* Initialize properties */
    open_property.readable = true;
    open_property.writeable = true;
    open_property.min = 0;
    open_property.max = 1;
    strlcpy(open_property.name, "open", sizeof(open_property.name));
    open_property.value_type = PROPERTY_TYPE_INT;
    open_property.value.int_value = 1;  /* 开机默认未锁定 */

    lock_ttl_property.readable = true;
    lock_ttl_property.writeable = true;
    lock_ttl_property.min = 0;
    lock_ttl_property.max = SK02_LOCK_TTL_MAX_S;
    strlcpy(lock_ttl_property.name, "lock_ttl", sizeof(lock_ttl_property.name));
    lock_ttl_property.value_type = PROPERTY_TYPE_INT;
    lock_ttl_property.value.int_value = 0;

    button0_property.readable = true;
    button0_property.writeable = false;
    button0_property.min = 0;
    button0_property.max = 1;
    strlcpy(button0_property.name, "button0", sizeof(button0_property.name));
    button0_property.value_type = PROPERTY_TYPE_INT;
    button0_property.value.int_value = 0;

    button1_property.readable = true;
    button1_property.writeable = false;
    button1_property.min = 0;
    button1_property.max = 1;
    strlcpy(button1_property.name, "button1", sizeof(button1_property.name));
    button1_property.value_type = PROPERTY_TYPE_INT;
    button1_property.value.int_value = 0;

    /* Configure K3/K4 inputs (external 10k pull-ups on SK02 V1.0) */
    gpio_config_t key_io = {
        .pin_bit_mask = (1ULL << SK02_KEY1_GPIO) | (1ULL << SK02_KEY2_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key_io));

    sk02_power_key_adc_init();

    s_ttl_mutex = xSemaphoreCreateMutex();
    if (s_ttl_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create lock TTL mutex");
    }

    if (s_ttl_mutex != NULL &&
        xTaskCreate(sk02_control_task, "sk02_ctrl", 3072, NULL, 6, NULL) == pdPASS) {
        s_ctrl_task_ready = true;
    } else {
        s_ctrl_task_ready = false;
        ESP_LOGE(TAG, "Failed to create sk02_ctrl task");
    }
}

esp_err_t on_device_first_ready(void)
{
    return s_ctrl_task_ready ? ESP_OK : ESP_ERR_NO_MEM;
}

void on_device_before_sleep(void)
{
    ESP_LOGI(TAG, "Sleep timeout: stopping Wi-Fi and switching to unlocked offline mode (open=1)");
    if (s_ttl_mutex) {
        xSemaphoreTake(s_ttl_mutex, portMAX_DELAY);
    }
    if (s_lock_deadline_us > 0) {
        sk02_release_locked(esp_timer_get_time(), "offline");
    }
    if (s_ttl_mutex) {
        xSemaphoreGive(s_ttl_mutex);
    }

    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(TAG, "esp_wifi_stop returned %s", esp_err_to_name(err));
    }
}
