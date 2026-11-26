#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>

#include "sdkconfig.h"
#include "base_device.h"
#include "device_common.h"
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

/* Properties */
device_property_t open_property;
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

static void sk02_handle_button_event(int idx, bool pressed)
{
    const char *prop_name = (idx == 0) ? "button0" : "button1";
    const char *click_action = (idx == 0) ? "key0_clicked" : "key1_clicked";
    const char *key_label = (idx == 0) ? "K3" : "K4";

    device_update_property_int(prop_name, pressed ? 1 : 0);
    get_property((char *)prop_name, 0);

    if (pressed) {
        sk02_publish_key_clicked(click_action);
        if (open_property.value.int_value != 0) {
            sk02_lock_pulse(SK02_UNLOCK_PULSE_MS, key_label);
        } else {
            ESP_LOGI(TAG, "%s pressed while locked (open=0): unlock blocked", key_label);
        }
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

    while (1) {
        int64_t now = esp_timer_get_time();

        if (!s_shutdown_requested) {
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
    if (strcmp(property_name, "open") == 0) {
        int unlocked = (property_value->valueint != 0) ? 1 : 0;
        open_property.value.int_value = unlocked;
        if (unlocked) {
            sk02_lock_pulse(SK02_UNLOCK_PULSE_MS, "set_open");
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
        sk02_lock_pulse(SK02_UNLOCK_PULSE_MS, "action_unlock");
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

    if (xTaskCreate(sk02_control_task, "sk02_ctrl", 3072, NULL, 6, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create sk02_ctrl task");
    }
}

esp_err_t on_device_first_ready(void)
{
    return ESP_OK;
}

void on_device_before_sleep(void)
{
    ESP_LOGI(TAG, "Sleep timeout: stopping Wi-Fi and switching to unlocked offline mode (open=1)");
    device_update_property_int("open", 1);

    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(TAG, "esp_wifi_stop returned %s", esp_err_to_name(err));
    }
}
