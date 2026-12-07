#include "TD01.h"
#include "esp_log.h"
#include "iot_button.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "device_common.h"
#include "base_device.h"
#include "cJSON.h"

#define DIMMABLE_GPIO_0 GPIO_NUM_6
#define DIMMABLE_GPIO_1 GPIO_NUM_7

#define ONOFF_GPIO_0 GPIO_NUM_2
#define ONOFF_GPIO_1 GPIO_NUM_3

#define LEDC_TIMER              LEDC_TIMER_0
#define LEDC_MODE               LEDC_LOW_SPEED_MODE
#define LEDC_OUTPUT_IO          (5) // Define the output GPIO
#define LEDC_CHANNEL            LEDC_CHANNEL_0
#define LEDC_DUTY_RES           LEDC_TIMER_13_BIT // Set duty resolution to 13 bits
#define LEDC_DUTY               (4095) // Set duty to 50%. ((2 ** 13) - 1) * 50% = 4095
#define LEDC_FREQUENCY          (1000) // Frequency in Hertz. Set frequency at 5 kHz

#define GPIO_INPUT_TOUCH_SENSER     GPIO_NUM_4
#define GPIO_INPUT_PIN_SEL  (1ULL<<GPIO_INPUT_TOUCH_SENSER) 

#define ESP_INTR_FLAG_DEFAULT 0

static const char *TAG = "td01";

device_property_t power_property;
extern device_property_t device_type_property;
extern device_property_t sleep_time_property;
extern device_property_t battery_property;

device_property_t *device_properties[] = {
    &device_type_property,
    &power_property,
    &sleep_time_property,
    &battery_property,
};

DEVICE_PROPERTIES_NUM_DEFINE(device_properties);

void button_single_click_cb(void *arg,void *usr_data)
{
    ESP_LOGI(TAG, "BUTTON_SINGLE_CLICK");
    // publish mqtt message {'method':'action', 'action':'key_boot_clicked'}
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "method", "action");
    cJSON_AddStringToObject(root, "action", "key_boot_clicked");
    device_publish_event(root);
}

void on_mqtt_msg_process(char *topic, cJSON *root){

}

void on_set_property(char *property_name, cJSON *property_value, int msg_id){
    //ESP_LOGI(TAG, "on_set_property property_name:%s", property_name);
    if(strcmp(property_name, "power") == 0){
        control_ledc(LEDC_CHANNEL_1, power_property.value.int_value);    
    }
}

void on_device_init(void){
    ESP_LOGI(TAG, "on_device_init property num:%d",device_properties_num);
    // init power_property, it is a int between 0 and 255
    power_property.readable = true;
    power_property.writeable = true;
    strcpy(power_property.name, "power");
    power_property.value_type = PROPERTY_TYPE_INT;
    power_property.value.int_value = 0;

        // create gpio button
    button_config_t gpio_btn_cfg = {
        .type = BUTTON_TYPE_GPIO,
        .long_press_time = CONFIG_BUTTON_LONG_PRESS_TIME_MS,
        .short_press_time = CONFIG_BUTTON_SHORT_PRESS_TIME_MS,
        .gpio_button_config = {
            .gpio_num = 9,
            .active_level = 0,
        },
    };
    button_handle_t gpio_btn = iot_button_create(&gpio_btn_cfg);
    if(NULL == gpio_btn) {
        ESP_LOGE(TAG, "Button create failed");
    }
    iot_button_register_cb(gpio_btn, BUTTON_SINGLE_CLICK, button_single_click_cb,NULL);

    dimmable_plug_pwm_init();
}

esp_err_t on_device_first_ready(void){
    return ESP_OK;
}
void on_action(cJSON *root){

}

#define TD01_FADE_STEP_INTERVAL_US (20000)  // 20ms per software fade step
#define TD01_FADE_STEPS            (40)     // ~800ms smooth transition

static StaticSemaphore_t s_td01_mutex_buf;
static SemaphoreHandle_t s_td01_mutex = NULL;
static esp_timer_handle_t s_td01_fade_timer = NULL;
static ledc_channel_t s_td01_channel = LEDC_CHANNEL_1;
static uint32_t s_td01_cur_duty = 0;
static uint32_t s_td01_target_duty = 0;
static uint32_t s_td01_step_duty = 0;

static void td01_ensure_mutex(void)
{
    if (!s_td01_mutex) {
        s_td01_mutex = xSemaphoreCreateMutexStatic(&s_td01_mutex_buf);
    }
}

static void td01_fade_timer_cb(void *arg)
{
    (void)arg;
    td01_ensure_mutex();
    xSemaphoreTake(s_td01_mutex, portMAX_DELAY);

    if (device_is_ota_output_locked()) {
        if (s_td01_fade_timer) {
            (void)esp_timer_stop(s_td01_fade_timer);
        }
        s_td01_cur_duty = 0;
        s_td01_target_duty = 0;
        s_td01_step_duty = 0;
        (void)ledc_stop(LEDC_MODE, s_td01_channel, 0);
        xSemaphoreGive(s_td01_mutex);
        return;
    }

    if (s_td01_cur_duty == s_td01_target_duty) {
        if (s_td01_fade_timer) {
            (void)esp_timer_stop(s_td01_fade_timer);
        }
        xSemaphoreGive(s_td01_mutex);
        return;
    }

    uint32_t step = s_td01_step_duty > 0 ? s_td01_step_duty : 1;
    if (s_td01_cur_duty < s_td01_target_duty) {
        uint32_t rem = s_td01_target_duty - s_td01_cur_duty;
        s_td01_cur_duty += (rem <= step) ? rem : step;
    } else {
        uint32_t rem = s_td01_cur_duty - s_td01_target_duty;
        s_td01_cur_duty -= (rem <= step) ? rem : step;
    }

    (void)ledc_set_duty(LEDC_MODE, s_td01_channel, s_td01_cur_duty);
    (void)ledc_update_duty(LEDC_MODE, s_td01_channel);

    if (s_td01_cur_duty == s_td01_target_duty && s_td01_fade_timer) {
        (void)esp_timer_stop(s_td01_fade_timer);
    }

    xSemaphoreGive(s_td01_mutex);
}

void control_ledc(ledc_channel_t channel, uint32_t duty)
{
    td01_ensure_mutex();
    xSemaphoreTake(s_td01_mutex, portMAX_DELAY);

    s_td01_channel = channel;
    if (device_is_ota_output_locked()) {
        if (s_td01_fade_timer) {
            (void)esp_timer_stop(s_td01_fade_timer);
        }
        s_td01_cur_duty = 0;
        s_td01_target_duty = 0;
        s_td01_step_duty = 0;
        (void)ledc_stop(LEDC_MODE, channel, 0);
        xSemaphoreGive(s_td01_mutex);
        return;
    }

    ESP_LOGI(TAG, "control_ledc CHANNEL: %d DUTY: %ld", channel, duty);
    uint32_t target;
    if (duty < 2) target = 0;
    else if (duty > 254) target = 8191;
    else target = duty * 32;

    if (s_td01_fade_timer) {
        (void)esp_timer_stop(s_td01_fade_timer);
    }

    if (target == 0 || target == s_td01_cur_duty || !s_td01_fade_timer) {
        s_td01_cur_duty = target;
        s_td01_target_duty = target;
        s_td01_step_duty = 0;
        (void)ledc_set_duty(LEDC_MODE, channel, target);
        (void)ledc_update_duty(LEDC_MODE, channel);
        xSemaphoreGive(s_td01_mutex);
        return;
    }

    uint32_t delta = (target > s_td01_cur_duty) ? (target - s_td01_cur_duty) : (s_td01_cur_duty - target);
    uint32_t step = (delta + TD01_FADE_STEPS - 1) / TD01_FADE_STEPS;
    if (step == 0) {
        step = 1;
    }
    s_td01_target_duty = target;
    s_td01_step_duty = step;
    if (esp_timer_start_periodic(s_td01_fade_timer, TD01_FADE_STEP_INTERVAL_US) != ESP_OK) {
        s_td01_cur_duty = target;
        s_td01_step_duty = 0;
        (void)ledc_set_duty(LEDC_MODE, channel, target);
        (void)ledc_update_duty(LEDC_MODE, channel);
    }

    xSemaphoreGive(s_td01_mutex);
}

void on_device_safe_stop(void)
{
    td01_ensure_mutex();
    xSemaphoreTake(s_td01_mutex, portMAX_DELAY);

    power_property.value.int_value = 0;
    if (s_td01_fade_timer) {
        (void)esp_timer_stop(s_td01_fade_timer);
    }
    s_td01_cur_duty = 0;
    s_td01_target_duty = 0;
    s_td01_step_duty = 0;
    (void)ledc_set_duty(LEDC_MODE, LEDC_CHANNEL_1, 0);
    (void)ledc_update_duty(LEDC_MODE, LEDC_CHANNEL_1);
    (void)ledc_stop(LEDC_MODE, LEDC_CHANNEL_1, 0);

    xSemaphoreGive(s_td01_mutex);
}

void dimmable_plug_pwm_init(void)
{
    ESP_LOGI(TAG, "dimmable_plug_pwm_init");
    td01_ensure_mutex();
    // Prepare and then apply the LEDC PWM timer configuration
    ledc_timer_config_t ledc_timer = {
        .speed_mode       = LEDC_MODE,
        .duty_resolution  = LEDC_DUTY_RES,
        .timer_num        = LEDC_TIMER,
        .freq_hz          = LEDC_FREQUENCY,  // Set output frequency at 5 kHz
        .clk_cfg          = LEDC_AUTO_CLK
    };
    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

    // Prepare and then apply the LEDC PWM channel configuration
    ledc_channel_config_t ledc_channel = {
        .gpio_num       = DIMMABLE_GPIO_1,
        .speed_mode     = LEDC_MODE,
        .channel        = LEDC_CHANNEL_1,
        .intr_type      = LEDC_INTR_DISABLE,
        .timer_sel      = LEDC_TIMER,
        .duty           = 0, // Set duty to 0%
        .hpoint         = 0
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ledc_channel));

    ESP_ERROR_CHECK(ledc_set_duty(LEDC_MODE, LEDC_CHANNEL_1, 0));
    ESP_ERROR_CHECK(ledc_update_duty(LEDC_MODE, LEDC_CHANNEL_1));

    // Use a software step timer instead of ledc_fade_func_install()/ledc_fade_stop()
    // to avoid the ESP-IDF v5.2.3 ledc_fade_stop() FSM race assertion panic.
    if (!s_td01_fade_timer) {
        const esp_timer_create_args_t timer_args = {
            .callback = td01_fade_timer_cb,
            .name = "td01_fade",
            .dispatch_method = ESP_TIMER_TASK,
            .skip_unhandled_events = true,
        };
        esp_err_t err = esp_timer_create(&timer_args, &s_td01_fade_timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create TD01 fade timer: %s", esp_err_to_name(err));
        }
    }
}

void on_device_before_sleep(void){
    // TD01 device has no special cleanup before sleep
}
