#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/adc.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "base_device.h"
#include "device_common.h"

extern void device_ble_update_property(int index);

static const char *TAG = "CUNZHI01";

// GPIO Definitions
#define GPIO_MOTOR       7   // PWM, shared with LED
#define GPIO_BAT_ADC     0   // ADC1_CH0
#define GPIO_BOOST_ADC   1   // ADC1_CH1
#define GPIO_PRESS1      2   // ADC1_CH2
#define GPIO_PRESS2      3   // ADC1_CH3
#define GPIO_PULSE_DIR_A 4   // Output
#define GPIO_PULSE_DIR_B 5   // Output
#define GPIO_PULSE_BOOST 6   // PWM
#define GPIO_BAT_EN      19  // Output

// Motor PWM Configuration
#define MOTOR_TIMER              LEDC_TIMER_0
#define MOTOR_MODE               LEDC_LOW_SPEED_MODE
#define MOTOR_CHANNEL            LEDC_CHANNEL_0
#define MOTOR_DUTY_RES           LEDC_TIMER_13_BIT // 8191 resolution
#define MOTOR_FREQ               5000

#ifndef CONFIG_CUNZHI01_MOTOR_PWM_TEST
// Off at 0. The test motor first spun at 9 PWM counts.
// For power 1..255: round(9 + 8182 * expm1(1.8 * (power - 1) / 254) / expm1(1.8)).
static const uint16_t motor_duty_by_power[] = {
       0,    9,   21,   32,   44,   56,   67,   79,
      91,  104,  116,  128,  140,  153,  165,  178,
     191,  204,  216,  229,  243,  256,  269,  282,
     296,  309,  323,  337,  351,  365,  379,  393,
     407,  421,  436,  450,  465,  480,  495,  510,
     525,  540,  555,  571,  586,  602,  618,  633,
     649,  665,  682,  698,  714,  731,  748,  764,
     781,  798,  815,  833,  850,  868,  885,  903,
     921,  939,  957,  975,  994, 1012, 1031, 1050,
    1069, 1088, 1107, 1126, 1146, 1165, 1185, 1205,
    1225, 1245, 1265, 1286, 1306, 1327, 1348, 1369,
    1390, 1412, 1433, 1455, 1477, 1499, 1521, 1543,
    1565, 1588, 1611, 1634, 1657, 1680, 1703, 1727,
    1751, 1775, 1799, 1823, 1847, 1872, 1897, 1922,
    1947, 1972, 1998, 2023, 2049, 2075, 2101, 2128,
    2154, 2181, 2208, 2235, 2263, 2290, 2318, 2346,
    2374, 2402, 2431, 2460, 2489, 2518, 2547, 2577,
    2606, 2636, 2667, 2697, 2728, 2759, 2790, 2821,
    2853, 2884, 2916, 2948, 2981, 3014, 3046, 3080,
    3113, 3146, 3180, 3214, 3249, 3283, 3318, 3353,
    3388, 3424, 3460, 3496, 3532, 3569, 3606, 3643,
    3680, 3718, 3756, 3794, 3832, 3871, 3910, 3949,
    3989, 4029, 4069, 4109, 4150, 4191, 4232, 4274,
    4315, 4358, 4400, 4443, 4486, 4529, 4573, 4617,
    4661, 4706, 4751, 4796, 4841, 4887, 4934, 4980,
    5027, 5074, 5122, 5170, 5218, 5266, 5315, 5365,
    5414, 5464, 5514, 5565, 5616, 5668, 5719, 5771,
    5824, 5877, 5930, 5984, 6038, 6092, 6147, 6202,
    6258, 6314, 6370, 6427, 6484, 6542, 6600, 6658,
    6717, 6776, 6836, 6896, 6956, 7017, 7078, 7140,
    7202, 7265, 7328, 7392, 7456, 7520, 7585, 7651,
    7717, 7783, 7850, 7917, 7985, 8053, 8122, 8191,
};
_Static_assert(sizeof(motor_duty_by_power) / sizeof(motor_duty_by_power[0]) == 256,
               "Expected one duty value per motor power level");
#endif

// Boost PWM Configuration
#define BOOST_TIMER              LEDC_TIMER_1
#define BOOST_MODE               LEDC_LOW_SPEED_MODE
#define BOOST_CHANNEL            LEDC_CHANNEL_1
#define BOOST_DUTY_RES           8 // 8 bit resolution for frequency control
#define BOOST_FREQ               10000 // Initial frequency 10kHz

// Properties
device_property_t power_property;
device_property_t voltage_property;
device_property_t pressure_property;
device_property_t pressure1_property;
device_property_t report_delay_ms_property;
device_property_t shock_property;
device_property_t delay_property;
device_property_t safe_property;

// Game properties
device_property_t game_mode_property;
device_property_t game_duration_property;
device_property_t game_fly_dur_property;
device_property_t game_e_vol_property;
device_property_t game_e_dur_property;
device_property_t game_p1_thresh_property;
device_property_t game_p2_thresh_property;
device_property_t game_m_dur_property;
device_property_t game_m_power_property;
device_property_t game_m_step_property;
device_property_t game_cooldown_property;
device_property_t game_kegel_t_property;
device_property_t game_cz_count_property;

extern device_property_t device_type_property;
extern device_property_t sleep_time_property;
extern device_property_t battery_property;

device_property_t *device_properties[] = {
    &device_type_property,
    &sleep_time_property,
    &battery_property,
    &power_property,
    &voltage_property,
    &shock_property,
    &delay_property,
    &safe_property,
    &pressure_property,
    &pressure1_property,
    &report_delay_ms_property,
    &game_mode_property,
    &game_duration_property,
    &game_fly_dur_property,
    &game_e_vol_property,
    &game_e_dur_property,
    &game_p1_thresh_property,
    &game_p2_thresh_property,
    &game_m_dur_property,
    &game_m_power_property,
    &game_m_step_property,
    &game_cooldown_property,
    &game_kegel_t_property,
    &game_cz_count_property,
};

DEVICE_PROPERTIES_NUM_DEFINE(device_properties);

// Internal State
static esp_timer_handle_t discharge_timer;
static bool discharge_active = false;
static portMUX_TYPE s_discharge_mux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t s_cunzhi_output_mutex_buf;
static SemaphoreHandle_t s_cunzhi_output_mutex = NULL;
static uint32_t s_stop_epoch = 0;
static uint32_t s_game_mode_gen = 0;

static void cunzhi_ensure_mutex(void) {
    if (!s_cunzhi_output_mutex) {
        s_cunzhi_output_mutex = xSemaphoreCreateMutexStatic(&s_cunzhi_output_mutex_buf);
    }
}

static void cunzhi_notify_ble_property(const device_property_t *prop) {
    if (g_device_mode != MODE_BLE || !prop) {
        return;
    }
    for (int k = 0; k < device_properties_num; k++) {
        if (device_properties[k] == prop) {
            device_ble_update_property(k);
            return;
        }
    }
}

// Discharge State Machine
typedef enum {
    DISCHARGE_IDLE = 0,
    DISCHARGE_FORWARD,
    DISCHARGE_PAUSE,
    DISCHARGE_REVERSE,
    DISCHARGE_COMPLETE
} discharge_state_t;

static discharge_state_t discharge_state = DISCHARGE_IDLE;

// Forward declarations
static void init_gpio(void);
static void init_pwm(void);
static void init_adc(void);
static void init_timer(void);
static void motor_control(int power);
static void boost_control(int voltage);
static void report_task(void *arg);
static void pressure_task(void *arg);
static void battery_task(void *arg);
static void pulse_task(void *arg);
static void boost_pid_task(void *arg);
static void gameplay_task(void *arg);
static void nvs_cunzhi01_init(void);
static void nvs_cunzhi01_read(void);
static void nvs_cunzhi01_set(void);

// Initialize Properties
void init_properties(void) {
    power_property.readable = true;
    power_property.writeable = true;
    strcpy(power_property.name, "power");
    power_property.value_type = PROPERTY_TYPE_INT;
    power_property.value.int_value = 0;
    power_property.min = 0;
    power_property.max = 255;

    voltage_property.readable = true;
    voltage_property.writeable = true;
    strcpy(voltage_property.name, "voltage");
    voltage_property.value_type = PROPERTY_TYPE_INT;
    voltage_property.value.int_value = 0;
    voltage_property.min = 0;
    voltage_property.max = 75;

    shock_property.readable = true;
    shock_property.writeable = true;
    strcpy(shock_property.name, "shock");
    shock_property.value_type = PROPERTY_TYPE_INT;
    shock_property.value.int_value = 0;
    shock_property.min = 0;
    shock_property.max = 1;

    delay_property.readable = true;
    delay_property.writeable = true;
    strcpy(delay_property.name, "delay");
    delay_property.value_type = PROPERTY_TYPE_INT;
    delay_property.value.int_value = 30;
    delay_property.min = 20;
    delay_property.max = 1000;

    safe_property.readable = true;
    safe_property.writeable = true;
    strcpy(safe_property.name, "safe");
    safe_property.value_type = PROPERTY_TYPE_INT;
    safe_property.value.int_value = 1;
    safe_property.min = 0;
    safe_property.max = 1;

    pressure_property.readable = true;
    pressure_property.writeable = false;
    strcpy(pressure_property.name, "pressure");
    pressure_property.value_type = PROPERTY_TYPE_FLOAT;
    pressure_property.value.float_value = 0;

    pressure1_property.readable = true;
    pressure1_property.writeable = false;
    strcpy(pressure1_property.name, "pressure1");
    pressure1_property.value_type = PROPERTY_TYPE_FLOAT;
    pressure1_property.value.float_value = 0;

    report_delay_ms_property.readable = true;
    report_delay_ms_property.writeable = true;
    strcpy(report_delay_ms_property.name, "report_delay_ms");
    report_delay_ms_property.value_type = PROPERTY_TYPE_INT;
    report_delay_ms_property.value.int_value = 5000;
    report_delay_ms_property.min = 100;
    report_delay_ms_property.max = 10000;

    // Initialize Game Properties
    game_mode_property.readable = true;
    game_mode_property.writeable = true;
    strcpy(game_mode_property.name, "game_mode");
    game_mode_property.value_type = PROPERTY_TYPE_INT;
    game_mode_property.value.int_value = 0;

    game_duration_property.readable = true;
    game_duration_property.writeable = true;
    strcpy(game_duration_property.name, "game_duration");
    game_duration_property.value_type = PROPERTY_TYPE_INT;
    game_duration_property.value.int_value = 0;

    game_fly_dur_property.readable = true;
    game_fly_dur_property.writeable = true;
    strcpy(game_fly_dur_property.name, "game_fly_dur");
    game_fly_dur_property.value_type = PROPERTY_TYPE_INT;
    game_fly_dur_property.value.int_value = 60;

    game_e_vol_property.readable = true;
    game_e_vol_property.writeable = true;
    strcpy(game_e_vol_property.name, "game_e_vol");
    game_e_vol_property.value_type = PROPERTY_TYPE_INT;
    game_e_vol_property.value.int_value = 0;

    game_e_dur_property.readable = true;
    game_e_dur_property.writeable = true;
    strcpy(game_e_dur_property.name, "game_e_dur");
    game_e_dur_property.value_type = PROPERTY_TYPE_INT;
    game_e_dur_property.value.int_value = 0;

    game_p1_thresh_property.readable = true;
    game_p1_thresh_property.writeable = true;
    strcpy(game_p1_thresh_property.name, "game_p1_thresh");
    game_p1_thresh_property.value_type = PROPERTY_TYPE_FLOAT;
    game_p1_thresh_property.value.float_value = 0;

    game_p2_thresh_property.readable = true;
    game_p2_thresh_property.writeable = true;
    strcpy(game_p2_thresh_property.name, "game_p2_thresh");
    game_p2_thresh_property.value_type = PROPERTY_TYPE_FLOAT;
    game_p2_thresh_property.value.float_value = 0;

    game_m_dur_property.readable = true;
    game_m_dur_property.writeable = true;
    strcpy(game_m_dur_property.name, "game_m_dur");
    game_m_dur_property.value_type = PROPERTY_TYPE_INT;
    game_m_dur_property.value.int_value = 0;

    game_m_power_property.readable = true;
    game_m_power_property.writeable = true;
    strcpy(game_m_power_property.name, "game_m_power");
    game_m_power_property.value_type = PROPERTY_TYPE_INT;
    game_m_power_property.value.int_value = 0;

    game_m_step_property.readable = true;
    game_m_step_property.writeable = true;
    strcpy(game_m_step_property.name, "game_m_step");
    game_m_step_property.value_type = PROPERTY_TYPE_INT;
    game_m_step_property.value.int_value = 0;

    game_cooldown_property.readable = true;
    game_cooldown_property.writeable = true;
    strcpy(game_cooldown_property.name, "game_cooldown");
    game_cooldown_property.value_type = PROPERTY_TYPE_INT;
    game_cooldown_property.value.int_value = 0;

    game_kegel_t_property.readable = true;
    game_kegel_t_property.writeable = true;
    strcpy(game_kegel_t_property.name, "game_kegel_t");
    game_kegel_t_property.value_type = PROPERTY_TYPE_INT;
    game_kegel_t_property.value.int_value = 0;

    game_cz_count_property.readable = true;
    game_cz_count_property.writeable = true;
    strcpy(game_cz_count_property.name, "game_cz_count");
    game_cz_count_property.value_type = PROPERTY_TYPE_INT;
    game_cz_count_property.value.int_value = 0;
}

void on_device_init(void) {
    ESP_LOGI(TAG, "Initializing CUNZHI01 Device");
    cunzhi_ensure_mutex();
    init_properties();
    init_gpio();
    init_pwm();
    init_adc();
    init_timer();
    nvs_cunzhi01_init();
    nvs_cunzhi01_read();
    boost_control(0);
}

esp_err_t on_device_first_ready(void) {
    TaskHandle_t task_handles[6] = {NULL};

    // Prevent a partial task set from running if a later allocation fails.
    vTaskSuspendAll();
    bool created =
        xTaskCreate(report_task, "report_task", 4096, NULL, 5, &task_handles[0]) == pdPASS &&
        xTaskCreate(pressure_task, "pressure_task", 4096, NULL, 5, &task_handles[1]) == pdPASS &&
        xTaskCreate(battery_task, "battery_task", 4096, NULL, 1, &task_handles[2]) == pdPASS &&
        xTaskCreate(pulse_task, "pulse_task", 4096, NULL, 10, &task_handles[3]) == pdPASS &&
        xTaskCreate(boost_pid_task, "boost_pid_task", 4096, NULL, 6, &task_handles[4]) == pdPASS &&
        xTaskCreate(gameplay_task, "gameplay_task", 4096, NULL, 5, &task_handles[5]) == pdPASS;
    if (!created) {
        for (size_t i = 0; i < sizeof(task_handles) / sizeof(task_handles[0]); i++) {
            if (task_handles[i]) {
                vTaskDelete(task_handles[i]);
            }
        }
    }
    xTaskResumeAll();

    if (!created) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void on_set_property(char *property_name, cJSON *property_value, int msg_id) {
    if (strcmp(property_name, "power") == 0) {
        motor_control(power_property.value.int_value);
    } else if (strcmp(property_name, "voltage") == 0) {
        boost_control(voltage_property.value.int_value);
    } else if (strcmp(property_name, "shock") == 0) {
        ESP_LOGI(TAG, "Shock changed to: %d", shock_property.value.int_value);
        if (shock_property.value.int_value == 0) {
            boost_control(0);
        } else {
            boost_control(voltage_property.value.int_value);
        }
    } else if (strcmp(property_name, "safe") == 0) {
        nvs_cunzhi01_set();
    } else if (strcmp(property_name, "game_mode") == 0) {
        cunzhi_ensure_mutex();
        xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
        s_game_mode_gen++;
        xSemaphoreGive(s_cunzhi_output_mutex);
    }
}

void on_action(cJSON *root) {
    // No specific actions defined
}

void on_mqtt_msg_process(char *topic, cJSON *root) {
    // Standard processing
}

void on_device_safe_stop(void) {
    cunzhi_ensure_mutex();
    xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
    s_stop_epoch++;
    game_mode_property.value.int_value = 0;
    shock_property.value.int_value = 0;
    voltage_property.value.int_value = 0;
    power_property.value.int_value = 0;
    portENTER_CRITICAL(&s_discharge_mux);
    discharge_active = false;
    discharge_state = DISCHARGE_IDLE;
    portEXIT_CRITICAL(&s_discharge_mux);
    if (discharge_timer) {
        (void)esp_timer_stop(discharge_timer);
    }
    ledc_stop(MOTOR_MODE, MOTOR_CHANNEL, 0);
    ledc_stop(BOOST_MODE, BOOST_CHANNEL, 0);
    gpio_set_level(GPIO_PULSE_DIR_A, 0);
    gpio_set_level(GPIO_PULSE_DIR_B, 0);
    xSemaphoreGive(s_cunzhi_output_mutex);
}

void on_device_before_sleep(void) {
    on_device_safe_stop();
    gpio_set_level(GPIO_BAT_EN, 0);
}

// Hardware Initialization
static void init_gpio(void) {
    gpio_reset_pin(GPIO_BAT_EN);
    gpio_set_direction(GPIO_BAT_EN, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_BAT_EN, 0);

    gpio_reset_pin(GPIO_PULSE_DIR_A);
    gpio_set_direction(GPIO_PULSE_DIR_A, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_PULSE_DIR_A, 0);

    gpio_reset_pin(GPIO_PULSE_DIR_B);
    gpio_set_direction(GPIO_PULSE_DIR_B, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_PULSE_DIR_B, 0);
}

static void init_pwm(void) {
    // Motor PWM
    ledc_timer_config_t motor_timer = {
        .speed_mode = MOTOR_MODE,
        .duty_resolution = MOTOR_DUTY_RES,
        .timer_num = MOTOR_TIMER,
        .freq_hz = MOTOR_FREQ,
        .clk_cfg = LEDC_AUTO_CLK
    };
    ledc_timer_config(&motor_timer);

    ledc_channel_config_t motor_channel = {
        .gpio_num = GPIO_MOTOR,
        .speed_mode = MOTOR_MODE,
        .channel = MOTOR_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = MOTOR_TIMER,
        .duty = 0,
        .hpoint = 0
    };
    ledc_channel_config(&motor_channel);

    // Boost PWM
    ledc_timer_config_t boost_timer = {
        .speed_mode = BOOST_MODE,
        .duty_resolution = BOOST_DUTY_RES,
        .timer_num = BOOST_TIMER,
        .freq_hz = BOOST_FREQ,
        .clk_cfg = LEDC_AUTO_CLK
    };
    esp_err_t err = ledc_timer_config(&boost_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Boost timer config failed: %s", esp_err_to_name(err));
    }

    ledc_channel_config_t boost_channel = {
        .gpio_num = GPIO_PULSE_BOOST,
        .speed_mode = BOOST_MODE,
        .channel = BOOST_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BOOST_TIMER,
        .duty = 0,
        .hpoint = 0
    };
    err = ledc_channel_config(&boost_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Boost channel config failed: %s", esp_err_to_name(err));
    }
}

static void init_adc(void) {
    adc1_config_width(ADC_WIDTH_BIT_12);
    adc1_config_channel_atten(ADC1_CHANNEL_0, ADC_ATTEN_DB_11); // GPIO 0 (Bat)
    adc1_config_channel_atten(ADC1_CHANNEL_1, ADC_ATTEN_DB_11); // GPIO 1 (Boost ADC)
    adc1_config_channel_atten(ADC1_CHANNEL_2, ADC_ATTEN_DB_11); // GPIO 2 (Press1)
    adc1_config_channel_atten(ADC1_CHANNEL_3, ADC_ATTEN_DB_11); // GPIO 3 (Press2)
}

// Timer Callback for Pulse Discharge Sequence
static void timer_callback(void* arg) {
    (void)arg;
    portENTER_CRITICAL(&s_discharge_mux);
    bool active = discharge_active && !device_is_ota_output_locked();
    discharge_state_t state = discharge_state;
    if (!active) {
        discharge_active = false;
        discharge_state = DISCHARGE_IDLE;
    }
    portEXIT_CRITICAL(&s_discharge_mux);

    if (!active) {
        gpio_set_level(GPIO_PULSE_DIR_A, 0);
        gpio_set_level(GPIO_PULSE_DIR_B, 0);
        if (discharge_timer) {
            (void)esp_timer_stop(discharge_timer);
        }
        return;
    }

    switch (state) {
        case DISCHARGE_FORWARD:
            // Forward finished, pause
            gpio_set_level(GPIO_PULSE_DIR_A, 0);
            gpio_set_level(GPIO_PULSE_DIR_B, 0);
            portENTER_CRITICAL(&s_discharge_mux);
            if (discharge_active && !device_is_ota_output_locked()) {
                discharge_state = DISCHARGE_PAUSE;
                portEXIT_CRITICAL(&s_discharge_mux);
                esp_timer_start_once(discharge_timer, 150); // 150us pause
            } else {
                discharge_active = false;
                discharge_state = DISCHARGE_IDLE;
                portEXIT_CRITICAL(&s_discharge_mux);
            }
            break;
        case DISCHARGE_PAUSE:
            // Pause finished, reverse
            portENTER_CRITICAL(&s_discharge_mux);
            if (!discharge_active || device_is_ota_output_locked()) {
                discharge_active = false;
                discharge_state = DISCHARGE_IDLE;
                portEXIT_CRITICAL(&s_discharge_mux);
                gpio_set_level(GPIO_PULSE_DIR_A, 0);
                gpio_set_level(GPIO_PULSE_DIR_B, 0);
                break;
            }
            discharge_state = DISCHARGE_REVERSE;
            portEXIT_CRITICAL(&s_discharge_mux);
            gpio_set_level(GPIO_PULSE_DIR_A, 0);
            gpio_set_level(GPIO_PULSE_DIR_B, 1); // Reverse
            esp_timer_start_once(discharge_timer, 150); // 150us reverse
            break;
        case DISCHARGE_REVERSE:
            // Reverse finished, stop
            gpio_set_level(GPIO_PULSE_DIR_A, 0);
            gpio_set_level(GPIO_PULSE_DIR_B, 0);
            portENTER_CRITICAL(&s_discharge_mux);
            discharge_state = DISCHARGE_COMPLETE;
            discharge_active = false; // Sequence done
            portEXIT_CRITICAL(&s_discharge_mux);
            break;
        default:
            gpio_set_level(GPIO_PULSE_DIR_A, 0);
            gpio_set_level(GPIO_PULSE_DIR_B, 0);
            portENTER_CRITICAL(&s_discharge_mux);
            discharge_active = false;
            discharge_state = DISCHARGE_IDLE;
            portEXIT_CRITICAL(&s_discharge_mux);
            break;
    }
}

static void init_timer(void) {
    esp_timer_create_args_t timer_args = {
        .callback = timer_callback,
        .name = "discharge_timer",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = false
    };
    esp_timer_create(&timer_args, &discharge_timer);
}

// Control Functions (caller holds s_cunzhi_output_mutex)
static void motor_apply_locked(int power) {
    if (device_is_ota_output_locked()) {
        ledc_stop(MOTOR_MODE, MOTOR_CHANNEL, 0);
        return;
    }
    if (power < 0) power = 0;
    if (power > 255) power = 255;

#ifdef CONFIG_CUNZHI01_MOTOR_PWM_TEST
    uint32_t duty = (uint32_t)power;
#else
    uint32_t duty = motor_duty_by_power[power];
#endif
    ledc_set_duty(MOTOR_MODE, MOTOR_CHANNEL, duty);
    ledc_update_duty(MOTOR_MODE, MOTOR_CHANNEL);
}

static void motor_control(int power) {
    cunzhi_ensure_mutex();
    xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
    motor_apply_locked(power);
    xSemaphoreGive(s_cunzhi_output_mutex);
}

static void boost_apply_locked(int voltage) {
    if (device_is_ota_output_locked()) {
        ledc_stop(BOOST_MODE, BOOST_CHANNEL, 0);
        return;
    }
    int max_voltage = (safe_property.value.int_value == 1) ? 36 : 75;
    if (voltage < 0) voltage = 0;
    if (voltage > max_voltage) voltage = max_voltage;
    ESP_LOGI(TAG, "Boost changed to voltage: %d", voltage);
    if (shock_property.value.int_value == 0 || voltage == 0) {
        ledc_set_duty(BOOST_MODE, BOOST_CHANNEL, 0);
        ledc_update_duty(BOOST_MODE, BOOST_CHANNEL);
    }
}

static void boost_control(int voltage) {
    cunzhi_ensure_mutex();
    xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
    boost_apply_locked(voltage);
    xSemaphoreGive(s_cunzhi_output_mutex);
}

static void start_discharge_sequence(void) {
    cunzhi_ensure_mutex();
    xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
    if (!discharge_timer || device_is_ota_output_locked() ||
        shock_property.value.int_value != 1 || voltage_property.value.int_value <= 0) {
        xSemaphoreGive(s_cunzhi_output_mutex);
        return;
    }
    portENTER_CRITICAL(&s_discharge_mux);
    if (discharge_active || device_is_ota_output_locked()) {
        portEXIT_CRITICAL(&s_discharge_mux);
        xSemaphoreGive(s_cunzhi_output_mutex);
        return;
    }
    discharge_active = true;
    discharge_state = DISCHARGE_FORWARD;
    portEXIT_CRITICAL(&s_discharge_mux);
    
    // Start Forward
    gpio_set_level(GPIO_PULSE_DIR_A, 1);
    gpio_set_level(GPIO_PULSE_DIR_B, 0);
    
    if (esp_timer_start_once(discharge_timer, 150) != ESP_OK) { // 150us
        gpio_set_level(GPIO_PULSE_DIR_A, 0);
        gpio_set_level(GPIO_PULSE_DIR_B, 0);
        portENTER_CRITICAL(&s_discharge_mux);
        discharge_active = false;
        discharge_state = DISCHARGE_IDLE;
        portEXIT_CRITICAL(&s_discharge_mux);
    }
    xSemaphoreGive(s_cunzhi_output_mutex);
}

// Tasks
static void boost_pid_task(void *arg) {
    float kp = 1.0f;
    float ki = 0.1f;
    float kd = 0.0f;
    float integral = 0.0f;
    float prev_error = 0.0f;
    cunzhi_ensure_mutex();

    while (1) {
        if (device_is_ota_output_locked() ||
            shock_property.value.int_value == 0 ||
            voltage_property.value.int_value == 0) {
            integral = 0;
            prev_error = 0;
            xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
            if (device_is_ota_output_locked()) {
                ledc_stop(BOOST_MODE, BOOST_CHANNEL, 0);
            }
            xSemaphoreGive(s_cunzhi_output_mutex);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        int raw = adc1_get_raw(ADC1_CHANNEL_1);

        xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
        if (device_is_ota_output_locked() ||
            shock_property.value.int_value == 0 ||
            voltage_property.value.int_value == 0) {
            integral = 0;
            prev_error = 0;
            if (device_is_ota_output_locked()) {
                ledc_stop(BOOST_MODE, BOOST_CHANNEL, 0);
            }
            xSemaphoreGive(s_cunzhi_output_mutex);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        int target_v = voltage_property.value.int_value;
        int max_voltage = (safe_property.value.int_value == 1) ? 36 : 75;
        if (target_v > max_voltage) {
            target_v = max_voltage;
        }
        
        // R35 = 510k, R36 = 15k, ratio = 35
        float current_v = (raw / 4095.0f) * 3.3f * 35.0f;
        
        float error = target_v - current_v;
        integral += error;
        
        if (integral > 1000) integral = 1000;
        if (integral < -1000) integral = -1000;
        
        float derivative = error - prev_error;
        prev_error = error;
        
        float output = kp * error + ki * integral + kd * derivative;
        
        if (output > 200) output = 200; // Limit max duty to 200/255
        if (output < 0) output = 0;

        ledc_set_duty(BOOST_MODE, BOOST_CHANNEL, (uint32_t)output);
        ledc_update_duty(BOOST_MODE, BOOST_CHANNEL);
        xSemaphoreGive(s_cunzhi_output_mutex);
        
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void pulse_task(void *arg) {
    while (1) {
        if (!device_is_ota_output_locked() &&
            shock_property.value.int_value == 1 &&
            voltage_property.value.int_value > 0) {
            start_discharge_sequence();
        }
        int d = delay_property.value.int_value;
        if (d < 20) d = 20;
        if (d > 1000) d = 1000;
        vTaskDelay(pdMS_TO_TICKS(d));
    }
}

static float calculate_pressure(int raw) {
    float v_ref = 3.3f;
    float r_fixed = 1000.0f;
    float v = (raw / 4095.0f) * v_ref;
    float r = 0.0f;

    if (v >= 3.25f) {
        // Voltage near 3.3V -> Open circuit
        r = 99999.0f;
    } else if (v <= 0.05f) {
        // Voltage near 0V -> Short circuit
        r = 0.0f;
    } else {
        // Calculate resistance: Rx = (V_out * R_fixed) / (V_ref - V_out)
        r = (v * r_fixed) / (v_ref - v);
    }
    if (r < 100.0f) {
        return 800.0f; // 限制最大压力值
    } else if(r >= 99998.0f){
        return 0.0f;
    }
    return 80000.0f / r;
}

static void pressure_task(void *arg) {
    while (1) {
        int raw1 = adc1_get_raw(ADC1_CHANNEL_2);
        int raw2 = adc1_get_raw(ADC1_CHANNEL_3);
        
        float p1 = calculate_pressure(raw1);
        float p2 = calculate_pressure(raw2);

        float r11 = 0.5 * p1 + 0.5 * pressure_property.value.float_value;
        device_update_property_float("pressure", r11);

        float r22 = 0.5 * p2 + 0.5 * pressure1_property.value.float_value;
        device_update_property_float("pressure1", r22);
        
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static const int Battery_Level_Percent_Table[11] = {3466, 3541, 3586, 3618, 3653, 3701, 3767, 3853, 3955, 4066, 4178};

static int toPercentage(int voltage)
{
    int i = 0;
    if (voltage < Battery_Level_Percent_Table[0])
    {
        return 0;
    }

    for (i = 0; i < (sizeof(Battery_Level_Percent_Table) / sizeof(Battery_Level_Percent_Table[0])); i++)
    {
        if (voltage < Battery_Level_Percent_Table[i])
        {
            return i * 10 - (10UL * (int)(Battery_Level_Percent_Table[i] - voltage)) / (int)(Battery_Level_Percent_Table[i] - Battery_Level_Percent_Table[i - 1]);
        }
    }

    return 100;
}

static void battery_task(void *arg) {
    while (1) {
        gpio_set_level(GPIO_BAT_EN, 1);
        vTaskDelay(pdMS_TO_TICKS(20)); // Wait for stable
        int raw = adc1_get_raw(ADC1_CHANNEL_0);
        gpio_set_level(GPIO_BAT_EN, 0);

        // 参考 TD01/dianji，使用其 BAT_ADC_K 比例换算为实际电压，再转百分比
        float bat_v = raw / 363.2f;
        int voltage_mv = (int)(bat_v * 1000);
        int pct = toPercentage(voltage_mv);
        
        device_update_property_int("battery", pct);

        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}

static void report_task(void *arg) {
    while (1) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "method", "update");
        cJSON_AddNumberToObject(root, "pressure", pressure_property.value.float_value);
        cJSON_AddNumberToObject(root, "pressure1", pressure1_property.value.float_value);
        cJSON_AddNumberToObject(root, "battery", battery_property.value.int_value);
        cJSON_AddNumberToObject(root, "game_cz_count", game_cz_count_property.value.int_value);
        
        // Also report status
        mqtt_publish(root);

        int delay = report_delay_ms_property.value.int_value;
        if (delay < 100) delay = 100;
        vTaskDelay(pdMS_TO_TICKS(delay));
    }
}

// Gameplay Task State Variables
static int64_t game_start_time = 0;
static int64_t active_e_stim_end = 0;
static int64_t active_motor_end = 0;
static int64_t cooldown_end_time = 0;
static float current_motor_power = 0.0f;
static int no_kegel_time_ms = 0;
static int last_game_mode = 0;
static uint32_t last_stop_epoch = 0;
static uint32_t last_game_mode_gen = 0;
static bool cunzhi_count_armed = true;
static int64_t cunzhi_below_threshold_since = 0;

static void gameplay_reset_local_state(void) {
    last_game_mode = 0;
    current_motor_power = 0.0f;
    active_e_stim_end = 0;
    active_motor_end = 0;
    cooldown_end_time = 0;
    no_kegel_time_ms = 0;
    cunzhi_count_armed = true;
    cunzhi_below_threshold_since = 0;
}

static bool gameplay_can_commit_locked(uint32_t epoch, uint32_t mode_gen, int current_mode) {
    return !device_is_ota_output_locked() &&
           epoch == s_stop_epoch &&
           mode_gen == s_game_mode_gen &&
           game_mode_property.value.int_value == current_mode;
}

static void gameplay_task(void *arg) {
    (void)arg;
    cunzhi_ensure_mutex();

    while (1) {
        xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
        bool ota_locked = device_is_ota_output_locked();
        uint32_t epoch = s_stop_epoch;
        uint32_t mode_gen = s_game_mode_gen;
        int current_mode = game_mode_property.value.int_value;
        xSemaphoreGive(s_cunzhi_output_mutex);

        if (ota_locked) {
            gameplay_reset_local_state();
            last_stop_epoch = epoch;
            last_game_mode_gen = mode_gen;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (epoch != last_stop_epoch) {
            // Outputs and game_mode were already cleared by on_device_safe_stop().
            gameplay_reset_local_state();
            last_stop_epoch = epoch;
            last_game_mode_gen = mode_gen;
        }

        int64_t current_time = esp_timer_get_time();

        // Check for mode switch or explicit game_mode re-entry
        if (current_mode != last_game_mode || mode_gen != last_game_mode_gen) {
            bool committed = false;
            xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
            if (gameplay_can_commit_locked(epoch, mode_gen, current_mode)) {
                game_cz_count_property.value.int_value = 0;
                shock_property.value.int_value = 0;
                voltage_property.value.int_value = 0;
                power_property.value.int_value = 0;
                motor_apply_locked(0);
                boost_apply_locked(0);
                committed = true;
            }
            xSemaphoreGive(s_cunzhi_output_mutex);

            if (!committed) {
                gameplay_reset_local_state();
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }

            last_game_mode = current_mode;
            last_game_mode_gen = mode_gen;
            game_start_time = current_time;
            active_e_stim_end = 0;
            active_motor_end = 0;
            cooldown_end_time = 0;
            current_motor_power = 0.0f;
            no_kegel_time_ms = 0;
            cunzhi_count_armed = true;
            cunzhi_below_threshold_since = 0;

            cunzhi_notify_ble_property(&game_cz_count_property);
            cunzhi_notify_ble_property(&shock_property);
            cunzhi_notify_ble_property(&voltage_property);
            cunzhi_notify_ble_property(&power_property);
        }

        if (current_mode == 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        // Check for game timeout
        int duration_s = game_duration_property.value.int_value;
        if (duration_s > 0 && (current_time - game_start_time) > (int64_t)duration_s * 1000000) {
            bool committed = false;
            xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
            if (gameplay_can_commit_locked(epoch, mode_gen, current_mode)) {
                game_mode_property.value.int_value = 0;
                shock_property.value.int_value = 0;
                voltage_property.value.int_value = 0;
                power_property.value.int_value = 0;
                motor_apply_locked(0);
                boost_apply_locked(0);
                committed = true;
            }
            xSemaphoreGive(s_cunzhi_output_mutex);

            if (committed) {
                gameplay_reset_local_state();
                cunzhi_notify_ble_property(&game_mode_property);
                cunzhi_notify_ble_property(&shock_property);
                cunzhi_notify_ble_property(&voltage_property);
                cunzhi_notify_ble_property(&power_property);
            } else {
                gameplay_reset_local_state();
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        float p1 = pressure_property.value.float_value;
        float p2 = pressure1_property.value.float_value;

        if (current_mode == 1) { // Edging
            float p1_thresh = game_p1_thresh_property.value.float_value;
            int e_dur = game_e_dur_property.value.int_value;
            int e_vol = game_e_vol_property.value.int_value;
            int m_step = game_m_step_property.value.int_value;
            int cooldown = game_cooldown_property.value.int_value;
            int fly_dur_s = game_fly_dur_property.value.int_value;

            if (p1 < p1_thresh) {
                if (cunzhi_below_threshold_since == 0) {
                    cunzhi_below_threshold_since = current_time;
                } else if (!cunzhi_count_armed &&
                           current_time - cunzhi_below_threshold_since >= 5000000LL) {
                    cunzhi_count_armed = true;
                }
            } else {
                cunzhi_below_threshold_since = 0;
            }

            bool is_flying = false;
            if (duration_s > 0 && fly_dur_s > 0) {
                int64_t time_elapsed = current_time - game_start_time;
                int64_t time_remaining = ((int64_t)duration_s * 1000000) - time_elapsed;
                if (time_remaining <= (int64_t)fly_dur_s * 1000000 && time_remaining > 0) {
                    is_flying = true;
                }
            }

            if (current_time < cooldown_end_time) {
                // In punishment or cooldown
                bool turn_off_shock = (current_time > active_e_stim_end);
                bool committed = false;
                xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
                if (gameplay_can_commit_locked(epoch, mode_gen, current_mode)) {
                    if (turn_off_shock) {
                        shock_property.value.int_value = 0;
                        boost_apply_locked(0);
                    }
                    // Motor forced to 0 during cooldown/punishment
                    motor_apply_locked(0);
                    committed = true;
                }
                xSemaphoreGive(s_cunzhi_output_mutex);

                if (!committed) {
                    gameplay_reset_local_state();
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                current_motor_power = 0;
                if (turn_off_shock) {
                    cunzhi_notify_ble_property(&shock_property);
                }
            } else {
                if (p1 > p1_thresh && !is_flying) {
                    // Trigger punishment
                    bool committed = false;
                    bool inc_count = false;
                    xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
                    if (gameplay_can_commit_locked(epoch, mode_gen, current_mode)) {
                        power_property.value.int_value = 0;
                        motor_apply_locked(0);
                        voltage_property.value.int_value = e_vol;
                        shock_property.value.int_value = 1;
                        boost_apply_locked(e_vol);
                        if (cunzhi_count_armed) {
                            game_cz_count_property.value.int_value += 1;
                            inc_count = true;
                        }
                        committed = true;
                    }
                    xSemaphoreGive(s_cunzhi_output_mutex);

                    if (!committed) {
                        gameplay_reset_local_state();
                        vTaskDelay(pdMS_TO_TICKS(100));
                        continue;
                    }

                    current_motor_power = 0;
                    active_e_stim_end = current_time + (int64_t)e_dur * 1000;
                    cooldown_end_time = active_e_stim_end + (int64_t)cooldown * 1000;
                    if (inc_count) {
                        cunzhi_count_armed = false;
                    }

                    cunzhi_notify_ble_property(&power_property);
                    cunzhi_notify_ble_property(&voltage_property);
                    cunzhi_notify_ble_property(&shock_property);
                    if (inc_count) {
                        cunzhi_notify_ble_property(&game_cz_count_property);
                    }
                } else {
                    // Normal increase
                    float next_motor_power = current_motor_power + (m_step * 0.1f);
                    if (next_motor_power > 255.0f) next_motor_power = 255.0f;
                    int pwr = (int)next_motor_power;

                    bool committed = false;
                    xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
                    if (gameplay_can_commit_locked(epoch, mode_gen, current_mode)) {
                        power_property.value.int_value = pwr;
                        motor_apply_locked(pwr);
                        committed = true;
                    }
                    xSemaphoreGive(s_cunzhi_output_mutex);

                    if (!committed) {
                        gameplay_reset_local_state();
                        vTaskDelay(pdMS_TO_TICKS(100));
                        continue;
                    }

                    current_motor_power = next_motor_power;
                    cunzhi_notify_ble_property(&power_property);
                }
            }
        } else if (current_mode == 2) { // Kegel
            float p1_thresh = game_p1_thresh_property.value.float_value;
            float p2_thresh = game_p2_thresh_property.value.float_value;
            int e_dur = game_e_dur_property.value.int_value;
            int e_vol = game_e_vol_property.value.int_value;
            int m_dur = game_m_dur_property.value.int_value;
            int m_power = game_m_power_property.value.int_value;
            int cooldown = game_cooldown_property.value.int_value;
            int kegel_t = game_kegel_t_property.value.int_value;

            if (p1 < p1_thresh) {
                no_kegel_time_ms += 100;
            } else {
                no_kegel_time_ms = 0;
            }

            if (current_time < cooldown_end_time) {
                bool turn_off_shock = (current_time > active_e_stim_end);
                bool turn_off_motor = (current_time > active_motor_end);
                bool committed = false;
                xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
                if (gameplay_can_commit_locked(epoch, mode_gen, current_mode)) {
                    if (turn_off_shock) {
                        shock_property.value.int_value = 0;
                        boost_apply_locked(0);
                    }
                    if (turn_off_motor) {
                        power_property.value.int_value = 0;
                        motor_apply_locked(0);
                    }
                    committed = true;
                }
                xSemaphoreGive(s_cunzhi_output_mutex);

                if (!committed) {
                    gameplay_reset_local_state();
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                if (turn_off_shock) {
                    cunzhi_notify_ble_property(&shock_property);
                }
                if (turn_off_motor) {
                    cunzhi_notify_ble_property(&power_property);
                }
                no_kegel_time_ms = 0; // Don't accumulate during punishment/cooldown
            } else {
                bool cond_tiptoe = (p2 > p2_thresh);
                bool cond_kegel = (no_kegel_time_ms >= kegel_t);

                if (cond_tiptoe || cond_kegel) {
                    bool committed = false;
                    xSemaphoreTake(s_cunzhi_output_mutex, portMAX_DELAY);
                    if (gameplay_can_commit_locked(epoch, mode_gen, current_mode)) {
                        voltage_property.value.int_value = e_vol;
                        shock_property.value.int_value = 1;
                        boost_apply_locked(e_vol);
                        if (cond_kegel) {
                            power_property.value.int_value = m_power;
                            motor_apply_locked(m_power);
                        }
                        committed = true;
                    }
                    xSemaphoreGive(s_cunzhi_output_mutex);

                    if (!committed) {
                        gameplay_reset_local_state();
                        vTaskDelay(pdMS_TO_TICKS(100));
                        continue;
                    }

                    active_e_stim_end = current_time + (int64_t)e_dur * 1000;
                    if (cond_kegel) {
                        active_motor_end = current_time + (int64_t)m_dur * 1000;
                    }
                    int64_t punish_end = (active_e_stim_end > active_motor_end) ? active_e_stim_end : active_motor_end;
                    cooldown_end_time = punish_end + (int64_t)cooldown * 1000;
                    no_kegel_time_ms = 0;

                    cunzhi_notify_ble_property(&voltage_property);
                    cunzhi_notify_ble_property(&shock_property);
                    if (cond_kegel) {
                        cunzhi_notify_ble_property(&power_property);
                    }
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void nvs_cunzhi01_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static void nvs_cunzhi01_read(void) {
    nvs_handle_t my_handle;
    esp_err_t err = nvs_open("cunzhi01_store", NVS_READWRITE, &my_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error (%s) opening NVS handle!", esp_err_to_name(err));
    } else {
        int32_t safe_value = 1; // default value
        err = nvs_get_i32(my_handle, "safe", &safe_value);
        if (err == ESP_OK) {
            device_update_property_int("safe", safe_value);
        }
        nvs_close(my_handle);
    }
}

static void nvs_cunzhi01_set(void) {
    nvs_handle_t my_handle;
    esp_err_t err = nvs_open("cunzhi01_store", NVS_READWRITE, &my_handle);
    if (err == ESP_OK) {
        nvs_set_i32(my_handle, "safe", safe_property.value.int_value);
        nvs_commit(my_handle);
        nvs_close(my_handle);
    }
}
