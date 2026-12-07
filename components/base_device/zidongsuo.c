
#include "esp_log.h"
#include "iot_button.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "device_common.h"
#include "base_device.h"
#include "ota_update.h"
#include "cJSON.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#define BUTTON_PIN          6
#define SERVO_PIN           7
#define LED_PIN             10

#define LEDC_TIMER          LEDC_TIMER_0
#define LEDC_MODE           LEDC_LOW_SPEED_MODE
#define LEDC_CHANNEL        LEDC_CHANNEL_0
#define LEDC_DUTY_RES       LEDC_TIMER_13_BIT  // 13-bit resolution (0-8191)
#define LEDC_FREQUENCY      50                  // 50Hz for servo motor

static const char *TAG = "zidongsuo";

// Emergency mode flag and related variables
static volatile bool emergency_mode_flag = false;
static int64_t button_press_start_time = 0;
static bool button_is_pressed = false;
static bool long_press_triggered = false;

static StaticSemaphore_t s_servo_mutex_buf;
static SemaphoreHandle_t s_servo_mutex = NULL;
static TaskHandle_t s_emergency_task_handle = NULL;

static void zidongsuo_ensure_mutex(void)
{
    if (!s_servo_mutex) {
        s_servo_mutex = xSemaphoreCreateMutexStatic(&s_servo_mutex_buf);
    }
}

// Low battery detection counter
static int low_battery_count = 0;
static const int LOW_BATTERY_THRESHOLD_COUNT = 3;

// Function declarations
static void set_servo_angle_internal(float angle, bool allow_during_ota);
void set_servo_angle(float angle);
void emergency_mode_task(void *pvParameters);

// Define GPIO and ADC pins
#define BAT_EN_GPIO         GPIO_NUM_1    // GPIO pin connected to BAT_EN (adjust as needed)
#define BAT_ADC_CHANNEL     ADC_CHANNEL_0 // ADC channel for battery measurement (adjust as needed)
#define BAT_ADC_UNIT        ADC_UNIT_1    // ADC unit

// Voltage divider resistor values (in ohms)
#define R_TOP               27000.0f  // R14 (27k)
#define R_BOTTOM            10000.0f  // R17 (10k)


device_property_t open_property;
extern device_property_t device_type_property;
extern device_property_t sleep_time_property;
extern device_property_t battery_property;

device_property_t *device_properties[] = {
    &device_type_property,
    &open_property,
    &sleep_time_property,
    &battery_property,
};

DEVICE_PROPERTIES_NUM_DEFINE(device_properties);

void button_single_click_cb(void *arg, void *usr_data)
{
    ESP_LOGI(TAG, "BUTTON_SINGLE_CLICK");
    // publish mqtt message {'method':'action', 'action':'key_clicked'}
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "method", "action");
    cJSON_AddStringToObject(root, "action", "key_clicked");
    device_publish_event(root);
}

void button_press_down_cb(void *arg, void *usr_data)
{
    ESP_LOGI(TAG, "BUTTON_PRESS_DOWN");
    button_is_pressed = true;
    button_press_start_time = esp_timer_get_time();
    long_press_triggered = false;  // Reset long press trigger flag
}

void button_press_up_cb(void *arg, void *usr_data)
{
    ESP_LOGI(TAG, "BUTTON_PRESS_UP");
    button_is_pressed = false;
}

void on_mqtt_msg_process(char *topic, cJSON *root){

}

void on_set_property(char *property_name, cJSON *property_value, int msg_id){
    ESP_LOGI(TAG, "on_set_property property_name:%s", property_name);
    if(strcmp(property_name, "open") == 0){
        if (emergency_mode_flag) {
            ESP_LOGW(TAG, "Reject property open=%d while emergency mode is active", property_value->valueint);
            open_property.value.int_value = 1;
            gpio_set_level(LED_PIN, 0);
            return;
        }
        int value = property_value->valueint;
        open_property.value.int_value = value;
        
        // Update servo position
        float angle = value ? 0.0f : 180.0f;
        set_servo_angle(angle);
        
        // Update LED state
        gpio_set_level(LED_PIN, !value);
    }
}

// ADC calibration and handle variables
static adc_oneshot_unit_handle_t adc1_handle;
static adc_cali_handle_t adc_cali_handle = NULL;
static bool do_calibration = false;


void battery_measurement_init(void)
{
    // Configure BAT_EN GPIO as output
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << BAT_EN_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_conf);
    
    // Configure ADC
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = BAT_ADC_UNIT,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config, &adc1_handle));
    
    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_12,
        .atten = ADC_ATTEN_DB_11,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc1_handle, BAT_ADC_CHANNEL, &config));
    
    // Try to calibrate ADC
    adc_cali_handle_t handle = NULL;
    
    if (!do_calibration) {
        adc_cali_curve_fitting_config_t cali_config = {
            .unit_id = BAT_ADC_UNIT,
            .atten = ADC_ATTEN_DB_11,
            .bitwidth = ADC_BITWIDTH_12,
        };
        ESP_ERROR_CHECK(adc_cali_create_scheme_curve_fitting(&cali_config, &handle));
        do_calibration = true;
        adc_cali_handle = handle;
        ESP_LOGI(TAG, "Calibration scheme: Curve Fitting");
    } else {
        ESP_LOGW(TAG, "Curve Fitting calibration not supported, using default conversion");
        do_calibration = false;
    }
}

// Function to read battery voltage
float read_battery_voltage(void)
{
    // Enable the battery measurement circuit
    gpio_set_level(BAT_EN_GPIO, 1);
    
    // Small delay to allow the circuit to stabilize
    vTaskDelay(pdMS_TO_TICKS(10));
    
    // Read ADC value (take multiple samples for better accuracy)
    int adc_reading = 0;
    const int NUM_SAMPLES = 1;
    
    for (int i = 0; i < NUM_SAMPLES; i++) {
        int raw;
        ESP_ERROR_CHECK(adc_oneshot_read(adc1_handle, BAT_ADC_CHANNEL, &raw));
        adc_reading += raw;
    }
    adc_reading /= NUM_SAMPLES;
    
    // Disable the battery measurement circuit to save power
    gpio_set_level(BAT_EN_GPIO, 0);
    
    // Convert ADC reading to voltage
    int voltage_mv = 0;
    if (do_calibration) {
        ESP_ERROR_CHECK(adc_cali_raw_to_voltage(adc_cali_handle, adc_reading, &voltage_mv));
    } else {
        // If no calibration scheme, use a simple approximation (adjust for your specific hardware)
        voltage_mv = (adc_reading * 3300) / 4095;  // Assuming 3.3V reference and 12-bit ADC
    }
    
    // Calculate actual battery voltage considering the voltage divider
    float divider_ratio = (R_TOP + R_BOTTOM) / R_BOTTOM;
    float battery_voltage = (voltage_mv / 1000.0f) * divider_ratio;
    
    return battery_voltage;
}

// 电压值到电池百分比转换函数
static int toPercentage(float voltage)
{
    // 电压值转换为毫伏
    int voltage_mv = (int)(voltage * 1000);
    
    // 参考Battery.c中的电压百分比对照表
    const static int Battery_Level_Percent_Table[11] = {3000, 3650, 3700, 3740, 3760, 3795, 3840, 3910, 3980, 4070, 4200};
    
    int i = 0;
    if (voltage_mv < Battery_Level_Percent_Table[0])
    {
        return 0;
    }

    for (i = 1; i < 11; i++)
    {
        if (voltage_mv < Battery_Level_Percent_Table[i])
        {
            return i * 10 - (10 * (Battery_Level_Percent_Table[i] - voltage_mv)) / (Battery_Level_Percent_Table[i] - Battery_Level_Percent_Table[i - 1]);
        }
    }

    return 100;
}

// Function to periodically read battery voltage
void battery_task(void *pvParameters)
{
    while (1) {
        float battery_v = read_battery_voltage();
        ESP_LOGI(TAG, "Battery Voltage: %.2f V", battery_v);
        
        // 将电压值转换为百分比并设置到battery_property
        int battery_percentage = toPercentage(battery_v);
        device_update_property_int("battery", battery_percentage);
        ESP_LOGI(TAG, "Battery Percentage: %d%%", battery_percentage);
        
        // Check if battery is below 20% and count consecutive low readings
        if (battery_percentage < 20) {
            low_battery_count++;
            ESP_LOGI(TAG, "Battery below 20%% (count: %d/%d)", low_battery_count, LOW_BATTERY_THRESHOLD_COUNT);
            
            // Activate emergency mode only after 3 consecutive low readings
            if (low_battery_count >= LOW_BATTERY_THRESHOLD_COUNT) {
                ESP_LOGI(TAG, "Battery below 20%% for %d consecutive readings, activating emergency mode", LOW_BATTERY_THRESHOLD_COUNT);
                emergency_mode_flag = true;
                set_servo_angle_internal(0.0f, true);
                gpio_set_level(LED_PIN, 0);
                ota_request_emergency_abort();
                if (s_emergency_task_handle != NULL) {
                    xTaskNotifyGive(s_emergency_task_handle);
                }
            }
        } else {
            // Reset counter if battery is above 20%
            if (low_battery_count > 0) {
                ESP_LOGI(TAG, "Battery above 20%%, resetting low battery counter");
                low_battery_count = 0;
            }
        }
        
        // Wait for 30 seconds before next reading
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}

// Emergency mode task - opens device every 10 seconds when flag is set
void emergency_mode_task(void *pvParameters)
{
    (void)pvParameters;
    while (1) {
        // Check if button has been pressed for more than 60 seconds
        if (button_is_pressed && !long_press_triggered) {
            int64_t press_duration = esp_timer_get_time() - button_press_start_time;
            if (press_duration >= 60000000) { // 60 seconds in microseconds
                ESP_LOGI(TAG, "Button pressed for more than 60 seconds, activating emergency mode");
                emergency_mode_flag = true;
                long_press_triggered = true;  // Prevent multiple triggers
            }
        }
        
        if (emergency_mode_flag) {
            ESP_LOGI(TAG, "Emergency mode active - opening device");

            // 1. Drive servo to 0 deg (open) immediately bypassing OTA lock and update LED first.
            set_servo_angle_internal(0.0f, true);
            gpio_set_level(LED_PIN, 0);

            // 2. Abort any active Wi-Fi/BLE OTA immediately so it cannot commit/reboot over unlock.
            if (device_is_ota_output_locked() || ota_is_in_progress()) {
                ESP_LOGW(TAG, "Emergency unlock overrides active OTA; requesting immediate OTA abort");
                ota_request_emergency_abort();
            }

            // Allow servo mechanical travel window before BLE/MQTT notification traffic.
            vTaskDelay(pdMS_TO_TICKS(1000));

            // 3. Report property and event after physical unlock is engaged.
            device_update_property_int("open", 1);

            cJSON *root = cJSON_CreateObject();
            if (root) {
                cJSON_AddStringToObject(root, "method", "action");
                cJSON_AddStringToObject(root, "action", "emergency_open");
                device_publish_event(root);
            }

            // Wait remaining 9 seconds before next periodic emergency open reinforcement
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(9000));
        } else {
            // If not in emergency mode, check every second or wake immediately on low-battery trigger
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        }
    }
}

// Convert angle to PWM duty cycle
uint32_t angle_to_duty(float angle) {
    // Convert angle (0-180) to duty cycle (0-8191)
    // Servo expects pulse width between 0.5ms and 2.5ms within a 20ms period
    // 0.5ms/20ms = 2.5% duty, 2.5ms/20ms = 12.5% duty
    float duty_percent = (angle / 180.0) * (12.5 - 2.5) + 2.5;
    return (uint32_t)((duty_percent / 100.0) * 8191);
}

// Set servo angle
static void set_servo_angle_internal(float angle, bool allow_during_ota) {
    zidongsuo_ensure_mutex();
    xSemaphoreTake(s_servo_mutex, portMAX_DELAY);
    if (!allow_during_ota && emergency_mode_flag) {
        xSemaphoreGive(s_servo_mutex);
        ESP_LOGW(TAG, "Skip normal servo drive (%.1f) while emergency mode is active", angle);
        return;
    }
    if (!allow_during_ota && device_is_ota_output_locked()) {
        xSemaphoreGive(s_servo_mutex);
        ESP_LOGW(TAG, "Skip servo drive while OTA output lock is active");
        return;
    }
    uint32_t duty = angle_to_duty(angle);
    ESP_LOGI(TAG, "Setting angle to %.1f, duty: %lu", angle, duty);
    ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, duty);
    ledc_update_duty(LEDC_MODE, LEDC_CHANNEL);
    xSemaphoreGive(s_servo_mutex);
}

void set_servo_angle(float angle) {
    set_servo_angle_internal(angle, false);
}

void on_device_safe_stop(void) {
    zidongsuo_ensure_mutex();
    xSemaphoreTake(s_servo_mutex, portMAX_DELAY);
    if (emergency_mode_flag) {
        xSemaphoreGive(s_servo_mutex);
        ESP_LOGW(TAG, "Emergency mode active; preserve emergency open servo drive");
        return;
    }
    // Release servo PWM pulse cleanly without toggling lock/open semantics.
    ledc_stop(LEDC_MODE, LEDC_CHANNEL, 0);
    xSemaphoreGive(s_servo_mutex);
}

void on_device_init(void){
    ESP_LOGI(TAG, "on_device_init property num:%d", device_properties_num);
    
    // Initialize open_property
    open_property.readable = true;
    open_property.writeable = true;
    strcpy(open_property.name, "open");
    open_property.value_type = PROPERTY_TYPE_INT;
    open_property.value.int_value = 1;
    
    // Configure LED
    gpio_config_t io_conf = {};
    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pin_bit_mask = (1ULL << LED_PIN);
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_config(&io_conf);
    
    // Configure servo using LEDC
    ledc_timer_config_t ledc_timer = {
        .duty_resolution = LEDC_DUTY_RES,
        .freq_hz = LEDC_FREQUENCY,
        .speed_mode = LEDC_MODE,
        .timer_num = LEDC_TIMER
    };
    ledc_timer_config(&ledc_timer);

    ledc_channel_config_t ledc_channel = {
        .channel = LEDC_CHANNEL,
        .duty = 0,
        .gpio_num = SERVO_PIN,
        .speed_mode = LEDC_MODE,
        .timer_sel = LEDC_TIMER
    };
    ledc_channel_config(&ledc_channel);
    
    // Initial state - LED off initially
    gpio_set_level(LED_PIN, 1);
    set_servo_angle(0);
    
    // Create button with iot_button library
    button_config_t gpio_btn_cfg = {
        .type = BUTTON_TYPE_GPIO,
        .long_press_time = CONFIG_BUTTON_LONG_PRESS_TIME_MS,
        .short_press_time = CONFIG_BUTTON_SHORT_PRESS_TIME_MS,
        .gpio_button_config = {
            .gpio_num = BUTTON_PIN,
            .active_level = 0,
        },
    };
    button_handle_t gpio_btn = iot_button_create(&gpio_btn_cfg);
    if(NULL == gpio_btn) {
        ESP_LOGE(TAG, "Button create failed");
    }
    iot_button_register_cb(gpio_btn, BUTTON_SINGLE_CLICK, button_single_click_cb, NULL);
    iot_button_register_cb(gpio_btn, BUTTON_PRESS_DOWN, button_press_down_cb, NULL);
    iot_button_register_cb(gpio_btn, BUTTON_PRESS_UP, button_press_up_cb, NULL);
    
    // Initialize battery measurement
    battery_measurement_init();
    
    // Create battery monitoring task
    xTaskCreate(battery_task, "battery_task", 2048, NULL, 5, NULL);
    
    // Create emergency mode task at priority 6 (above OTA worker priority 5)
    BaseType_t emg_ret = xTaskCreate(emergency_mode_task, "emergency_mode_task", 3072, NULL, 6, &s_emergency_task_handle);
    if (emg_ret != pdPASS) {
        s_emergency_task_handle = NULL;
        ESP_LOGE(TAG, "Failed to create emergency_mode_task; forcing fail-safe open");
        emergency_mode_flag = true;
        open_property.value.int_value = 1;
        set_servo_angle_internal(0.0f, true);
        gpio_set_level(LED_PIN, 0);
        ota_request_emergency_abort();
    }
}

esp_err_t on_device_first_ready(void){
    // Initial servo position
    // set_servo_angle(0);
    return ESP_OK;
}

void on_action(cJSON *root){
    
}

void on_device_before_sleep(void){
    ESP_LOGI(TAG, "Device about to sleep, activating emergency mode");
    emergency_mode_flag = true;
}

