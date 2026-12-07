/*
 * SPDX-FileCopyrightText: 2021-2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

/****************************************************************************
 * This is a demo for bluetooth config wifi connection to ap. You can config ESP32 to connect a softap
 * or config ESP32 as a softap to be connected by other device. APP can be downloaded from github
 * android source code: https://github.com/EspressifApp/EspBlufi
 * iOS source code: https://github.com/EspressifApp/EspBlufiForiOS
 ****************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/lock.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "esp_bt.h"
#include "esp_bt_main.h"

#include "esp_blufi_api.h"
#include "blufi_example.h"
#include "device_common.h" // device_mode_t相关定义

#include "esp_blufi.h"
#include "mqtt_client.h"
#include "cJSON.h"
#include "esp_mac.h"
#include "device_ble_service.h"
#include "device_serial_debug.h"
#include "ota_update.h"

// self make header
#include "smqtt.h"

#include "driver/gpio.h"

#define EXAMPLE_WIFI_CONNECTION_MAXIMUM_RETRY CONFIG_EXAMPLE_WIFI_CONNECTION_MAXIMUM_RETRY
#define EXAMPLE_INVALID_REASON 255

static const char *BLE_RELEASE_TAG = "BLE_RELEASE";
static _lock_t s_ble_mode_lock = 0;
static bool s_ble_resources_released = false;
static bool s_ble_releasing = false;
static bool s_ble_runtime_ready = false;
static bool s_ble_release_pending = false;

bool app_enter_ble_mode(void)
{
    bool entered = false;
    _lock_acquire(&s_ble_mode_lock);
    if (!s_ble_releasing && !s_ble_resources_released) {
        g_device_mode = MODE_BLE;
        s_ble_release_pending = false;
        entered = true;
    }
    _lock_release(&s_ble_mode_lock);
    return entered;
}

void app_enter_wifi_mode(void)
{
    _lock_acquire(&s_ble_mode_lock);
    g_device_mode = MODE_WIFI;
    _lock_release(&s_ble_mode_lock);
}

static void log_ble_release_heap(const char *stage)
{
    ESP_LOGI(BLE_RELEASE_TAG, "BLE release heap [%s]: free=%u, largest=%u, min_free=%u",
             stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
}

void app_release_ble_resources(const char *reason)
{
    _lock_acquire(&s_ble_mode_lock);
    if (s_ble_resources_released || s_ble_releasing) {
        _lock_release(&s_ble_mode_lock);
        ESP_LOGI(BLE_RELEASE_TAG, "BLE resources already released or releasing");
        return;
    }

    if (g_device_mode == MODE_BLE || !smqtt_connected) {
        s_ble_release_pending = false;
        _lock_release(&s_ble_mode_lock);
        ESP_LOGI(BLE_RELEASE_TAG, "Skip BLE release (mode=%d, mqtt_connected=%d): %s",
                 (int)g_device_mode, (int)smqtt_connected, reason ? reason : "no reason");
        return;
    }

    if (!s_ble_runtime_ready) {
        s_ble_release_pending = true;
        _lock_release(&s_ble_mode_lock);
        ESP_LOGI(BLE_RELEASE_TAG, "BLE runtime is not ready, defer release: %s", reason ? reason : "no reason");
        return;
    }

    s_ble_releasing = true;
    s_ble_release_pending = false;
    _lock_release(&s_ble_mode_lock);

    ESP_LOGI(BLE_RELEASE_TAG, "release BLE resources: %s", reason ? reason : "no reason");
    log_ble_release_heap("before release");

    esp_err_t ret = esp_blufi_host_deinit();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(BLE_RELEASE_TAG, "esp_blufi_host_deinit failed: %s", esp_err_to_name(ret));
    }

    ESP_LOGI(BLE_RELEASE_TAG, "release local BLE buffers");
    device_ble_service_deinit();

    esp_bt_controller_status_t bt_status = esp_bt_controller_get_status();
    if (bt_status == ESP_BT_CONTROLLER_STATUS_ENABLED) {
        ESP_LOGI(BLE_RELEASE_TAG, "disable BT controller");
        ret = esp_bt_controller_disable();
        if (ret != ESP_OK) {
            ESP_LOGW(BLE_RELEASE_TAG, "esp_bt_controller_disable failed: %s", esp_err_to_name(ret));
        }
        bt_status = esp_bt_controller_get_status();
    }
    if (bt_status == ESP_BT_CONTROLLER_STATUS_INITED) {
        ESP_LOGI(BLE_RELEASE_TAG, "deinit BT controller");
        ret = esp_bt_controller_deinit();
        if (ret != ESP_OK) {
            ESP_LOGW(BLE_RELEASE_TAG, "esp_bt_controller_deinit failed: %s", esp_err_to_name(ret));
        }
    }

    ESP_LOGI(BLE_RELEASE_TAG, "release BLE controller memory");
    ret = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(BLE_RELEASE_TAG, "esp_bt_controller_mem_release(BLE) failed: %s", esp_err_to_name(ret));
    }

    _lock_acquire(&s_ble_mode_lock);
    s_ble_resources_released = true;
    s_ble_releasing = false;
    s_ble_runtime_ready = false;
    s_ble_release_pending = false;
    _lock_release(&s_ble_mode_lock);
    log_ble_release_heap("after release");
}
#define EXAMPLE_INVALID_RSSI -128

static void example_event_callback(esp_blufi_cb_event_t event, esp_blufi_cb_param_t *param);

static void app_blufi_event_callback(esp_blufi_cb_event_t event, esp_blufi_cb_param_t *param)
{
    switch (event) {
    case ESP_BLUFI_EVENT_SET_WIFI_OPMODE:
    case ESP_BLUFI_EVENT_REQ_CONNECT_TO_AP:
    case ESP_BLUFI_EVENT_REQ_DISCONNECT_FROM_AP:
    case ESP_BLUFI_EVENT_GET_WIFI_STATUS:
    case ESP_BLUFI_EVENT_RECV_STA_BSSID:
    case ESP_BLUFI_EVENT_RECV_STA_SSID:
    case ESP_BLUFI_EVENT_RECV_STA_PASSWD:
    case ESP_BLUFI_EVENT_RECV_SOFTAP_SSID:
    case ESP_BLUFI_EVENT_RECV_SOFTAP_PASSWD:
    case ESP_BLUFI_EVENT_RECV_SOFTAP_MAX_CONN_NUM:
    case ESP_BLUFI_EVENT_RECV_SOFTAP_AUTH_MODE:
    case ESP_BLUFI_EVENT_RECV_SOFTAP_CHANNEL:
    case ESP_BLUFI_EVENT_GET_WIFI_LIST:
        if (!device_ble_try_lock_wifi()) {
            esp_blufi_send_error_info(event == ESP_BLUFI_EVENT_GET_WIFI_LIST ?
                                     ESP_BLUFI_WIFI_SCAN_FAIL : ESP_BLUFI_MSG_STATE_ERROR);
            return;
        }
        if (event != ESP_BLUFI_EVENT_GET_WIFI_STATUS &&
            (ota_is_in_progress() || device_is_ota_output_locked())) {
            device_ble_unlock_wifi();
            BLUFI_INFO("Reject BluFi Wi-Fi operation (%d) while OTA is active\n", (int)event);
            esp_blufi_send_error_info(event == ESP_BLUFI_EVENT_GET_WIFI_LIST ?
                                     ESP_BLUFI_WIFI_SCAN_FAIL : ESP_BLUFI_MSG_STATE_ERROR);
            return;
        }
        example_event_callback(event, param);
        device_ble_unlock_wifi();
        break;
    default:
        example_event_callback(event, param);
        break;
    }
}

#define WIFI_LIST_NUM 10

static wifi_config_t sta_config;
static wifi_config_t ap_config;

/* FreeRTOS event group to signal when we are connected & ready to make a request */
static EventGroupHandle_t wifi_event_group;

/* The event group allows multiple bits for each event,
   but we only care about one event - are we connected
   to the AP with an IP? */
const int CONNECTED_BIT = BIT0;

static uint8_t example_wifi_retry = 0;

/* store the station info for send back to phone */
static bool gl_sta_connected = false;
static bool gl_sta_got_ip = false;
static bool ble_is_connected = false;
static uint8_t gl_sta_bssid[6];
static uint8_t gl_sta_ssid[32];
static int gl_sta_ssid_len;
static wifi_sta_list_t gl_sta_list;
static bool gl_sta_is_connecting = false;
static bool gl_sta_manual_disconnect = false;
static esp_blufi_extra_info_t gl_sta_conn_info;

static uint8_t macAddr[6];
char macStr[18];

void get_mac_address(void);


static const char *TAG = "SMARTDEVICE";
static const char *DEVICE_TYPE = "BASE_DEVICE";

volatile device_mode_t g_device_mode = MODE_WIFI;

void get_mac_address(void)
{
    esp_efuse_mac_get_default(macAddr);
    sprintf(macStr, "%02x%02x%02x%02x%02x%02x", macAddr[0], macAddr[1], macAddr[2], macAddr[3], macAddr[4], macAddr[5]);
    BLUFI_INFO("MAC Address: %s", macStr);
}


static void example_record_wifi_conn_info(int rssi, uint8_t reason)
{
    memset(&gl_sta_conn_info, 0, sizeof(esp_blufi_extra_info_t));
    if (gl_sta_is_connecting)
    {
        gl_sta_conn_info.sta_max_conn_retry_set = true;
        gl_sta_conn_info.sta_max_conn_retry = EXAMPLE_WIFI_CONNECTION_MAXIMUM_RETRY;
    }
    else
    {
        gl_sta_conn_info.sta_conn_rssi_set = true;
        gl_sta_conn_info.sta_conn_rssi = rssi;
        gl_sta_conn_info.sta_conn_end_reason_set = true;
        gl_sta_conn_info.sta_conn_end_reason = reason;
    }
}

static void example_wifi_connect(void)
{
    example_wifi_retry = 0;
    gl_sta_manual_disconnect = false;
    esp_err_t err = esp_wifi_connect();
    gl_sta_is_connecting = (err == ESP_OK || err == ESP_ERR_WIFI_CONN);
    example_record_wifi_conn_info(EXAMPLE_INVALID_RSSI, EXAMPLE_INVALID_REASON);
}

static bool example_wifi_reconnect(void)
{
    bool ret;
    if (gl_sta_is_connecting && example_wifi_retry++ < EXAMPLE_WIFI_CONNECTION_MAXIMUM_RETRY)
    {
        BLUFI_INFO("BLUFI WiFi starts reconnection\n");
        esp_err_t err = esp_wifi_connect();
        gl_sta_is_connecting = (err == ESP_OK || err == ESP_ERR_WIFI_CONN);
        example_record_wifi_conn_info(EXAMPLE_INVALID_RSSI, EXAMPLE_INVALID_REASON);
        ret = true;
    }
    else
    {
        ret = false;
    }
    return ret;
}

// Try default Wi-Fi 8s after boot if not connected
static void default_wifi_attempt_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(3000));
    while(true){
        vTaskDelay(pdMS_TO_TICKS(5000));
        EventBits_t bits = xEventGroupGetBits(wifi_event_group);

        // If BLE is connected or BLE mode is active, skip default attempt
        if (ble_is_connected || g_device_mode == MODE_BLE) {
            BLUFI_INFO("BLE active; skip default WiFi attempt\n");
            vTaskDelete(NULL);
            return;
        }

        // If OTA is active, never disturb Wi-Fi config or connection state
        if (ota_is_in_progress() || device_is_ota_output_locked()) {
            continue;
        }

        // If already connected and/or got IP, skip
        if (gl_sta_connected || (bits & CONNECTED_BIT)) {
            BLUFI_INFO("WiFi already connected or got IP; skip default WiFi attempt\n");
            vTaskDelete(NULL);
            return;
        }

        // If currently connecting to some AP, continue to avoid interference
        if (gl_sta_is_connecting) {
            BLUFI_INFO("WiFi is connecting; skip current default WiFi attempt\n");
            continue;
        }

        if (!device_ble_try_lock_wifi()) {
            vTaskDelete(NULL);
            return;
        }
        // If a non-default user configuration already exists, skip
        wifi_config_t cur;
        memset(&cur, 0, sizeof(cur));
        if (esp_wifi_get_config(WIFI_IF_STA, &cur) == ESP_OK && cur.sta.ssid[0] != '\0') {
            if (strcmp((char *)cur.sta.ssid, "easysmart") != 0 || strcmp((char *)cur.sta.password, "11111111") != 0) {
                device_ble_unlock_wifi();
                BLUFI_INFO("User WiFi config exists; skip default WiFi attempt\n");
                vTaskDelete(NULL);
                return;
            }
        }

        // Try default Wi-Fi
        wifi_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        strncpy((char *)cfg.sta.ssid, "easysmart", sizeof(cfg.sta.ssid) - 1);
        strncpy((char *)cfg.sta.password, "11111111", sizeof(cfg.sta.password) - 1);
        // Ensure default config is NOT persisted
        esp_err_t err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (err != ESP_OK) {
            device_ble_unlock_wifi();
            ESP_LOGW(TAG, "Skip default WiFi attempt: %s", esp_err_to_name(err));
            vTaskDelete(NULL);
            return;
        }
        esp_wifi_set_config(WIFI_IF_STA, &cfg);
        BLUFI_INFO("No WiFi after 8s, trying default SSID easysmart\n");
        example_wifi_connect();
        device_ble_unlock_wifi();
    }
}

static int softap_get_current_connection_number(void)
{
    esp_err_t ret;
    ret = esp_wifi_ap_get_sta_list(&gl_sta_list);
    if (ret == ESP_OK)
    {
        return gl_sta_list.num;
    }

    return 0;
}

static void ip_event_handler(void *arg, esp_event_base_t event_base,
                             int32_t event_id, void *event_data)
{
    wifi_mode_t mode;

    switch (event_id)
    {
    case IP_EVENT_STA_GOT_IP:
    {
        bool can_report_got_ip = false;
        _lock_acquire(&s_ble_mode_lock);
        if (g_device_mode != MODE_BLE && gl_sta_connected)
        {
            gl_sta_got_ip = true;
            can_report_got_ip = true;
        }
        _lock_release(&s_ble_mode_lock);

        if (!can_report_got_ip)
        {
            BLUFI_INFO("Ignore IP_EVENT_STA_GOT_IP (mode=%d, connected=%d)\n",
                       (int)g_device_mode, (int)gl_sta_connected);
            break;
        }
        esp_blufi_extra_info_t info;

        xEventGroupSetBits(wifi_event_group, CONNECTED_BIT);
        esp_wifi_get_mode(&mode);

        memset(&info, 0, sizeof(esp_blufi_extra_info_t));
        memcpy(info.sta_bssid, gl_sta_bssid, 6);
        info.sta_bssid_set = true;
        info.sta_ssid = gl_sta_ssid;
        info.sta_ssid_len = gl_sta_ssid_len;
        // ota_service_init(); // Auto OTA removed
        bool can_send_blufi = false;
        _lock_acquire(&s_ble_mode_lock);
        can_send_blufi = (g_device_mode != MODE_BLE &&
                          !s_ble_releasing &&
                          !s_ble_resources_released &&
                          ble_is_connected &&
                          gl_sta_connected);
        _lock_release(&s_ble_mode_lock);
        if (can_send_blufi)
        {
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_SUCCESS, softap_get_current_connection_number(), &info);
        }
        else
        {
            BLUFI_INFO("Skip BLUFI WiFi conn report (ble=%d, mode=%d)\n",
                       (int)ble_is_connected, (int)g_device_mode);
        }
        break;
    }
    default:
        break;
    }
    return;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    wifi_event_sta_connected_t *event;
    wifi_event_sta_disconnected_t *disconnected_event;
    wifi_mode_t mode;

    switch (event_id)
    {
    case WIFI_EVENT_STA_START:
        BLUFI_INFO("BLUFI WIFI_EVENT_STA_START\n");
        if (g_device_mode != MODE_BLE)
        {
            example_wifi_connect();
        }
        break;
    case WIFI_EVENT_STA_STOP:
        BLUFI_INFO("BLUFI WIFI_EVENT_STA_STOP\n");
        gl_sta_connected = false;
        gl_sta_is_connecting = false;
        gl_sta_got_ip = false;
        memset(gl_sta_ssid, 0, 32);
        memset(gl_sta_bssid, 0, 6);
        gl_sta_ssid_len = 0;
        xEventGroupClearBits(wifi_event_group, CONNECTED_BIT);
        mqtt_app_stop();
        break;
    case WIFI_EVENT_STA_CONNECTED:
        BLUFI_INFO("BLUFI WIFI_EVENT_STA_CONNECTED\n");
        if (g_device_mode == MODE_BLE)
        {
            BLUFI_INFO("Ignore WIFI_EVENT_STA_CONNECTED in BLE mode\n");
            break;
        }
        gl_sta_connected = true;
        gl_sta_is_connecting = false;
        gl_sta_manual_disconnect = false;
        event = (wifi_event_sta_connected_t *)event_data;
        memcpy(gl_sta_bssid, event->bssid, 6);
        memcpy(gl_sta_ssid, event->ssid, event->ssid_len);
        gl_sta_ssid_len = event->ssid_len;
        mqtt_app_start();
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        BLUFI_INFO("BLUFI WIFI_EVENT_STA_DISCONNECTED\n");
        disconnected_event = (wifi_event_sta_disconnected_t *)event_data;
        bool was_connected = gl_sta_connected;
        /* This is a workaround as ESP32 WiFi libs don't currently
           auto-reassociate. */
        gl_sta_connected = false;
        gl_sta_got_ip = false;
        memset(gl_sta_ssid, 0, 32);
        memset(gl_sta_bssid, 0, 6);
        gl_sta_ssid_len = 0;
        xEventGroupClearBits(wifi_event_group, CONNECTED_BIT);
        mqtt_app_stop();

        if (g_device_mode == MODE_BLE || gl_sta_manual_disconnect)
        {
            gl_sta_is_connecting = false;
            gl_sta_manual_disconnect = false;
        }
        else if (was_connected)
        {
            if (disconnected_event &&
                disconnected_event->reason == WIFI_REASON_ASSOC_LEAVE &&
                gl_sta_is_connecting)
            {
                // Switching AP via BluFi REQ_CONNECT_TO_AP already started a new connection.
                BLUFI_INFO("STA disconnected for AP switch while reconnect is active\n");
            }
            else
            {
                // Previously associated STA dropped unexpectedly; initiate bounded reconnection.
                BLUFI_INFO("STA dropped after association (reason=%u), reconnecting\n",
                           disconnected_event ? (unsigned)disconnected_event->reason : 0U);
                example_wifi_connect();
            }
        }
        else if (example_wifi_reconnect() == false)
        {
            gl_sta_is_connecting = false;
            if (disconnected_event)
            {
                example_record_wifi_conn_info(disconnected_event->rssi, disconnected_event->reason);
            }
        }
        break;
    case WIFI_EVENT_AP_START:
        BLUFI_INFO("BLUFI WIFI_EVENT_AP_START\n");
        esp_wifi_get_mode(&mode);

        /* TODO: get config or information of softap, then set to report extra_info */
        if (ble_is_connected == true)
        {
            if (gl_sta_connected)
            {
                esp_blufi_extra_info_t info;
                memset(&info, 0, sizeof(esp_blufi_extra_info_t));
                memcpy(info.sta_bssid, gl_sta_bssid, 6);
                info.sta_bssid_set = true;
                info.sta_ssid = gl_sta_ssid;
                info.sta_ssid_len = gl_sta_ssid_len;
                esp_blufi_send_wifi_conn_report(mode, gl_sta_got_ip ? ESP_BLUFI_STA_CONN_SUCCESS : ESP_BLUFI_STA_NO_IP, softap_get_current_connection_number(), &info);
            }
            else if (gl_sta_is_connecting)
            {
                esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONNECTING, softap_get_current_connection_number(), &gl_sta_conn_info);
            }
            else
            {
                esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_FAIL, softap_get_current_connection_number(), &gl_sta_conn_info);
            }
        }
        else
        {
            BLUFI_INFO("BLUFI BLE is not connected yet\n");
        }
        break;
    case WIFI_EVENT_SCAN_DONE:
    {
        uint16_t apCount = 0;
        esp_wifi_scan_get_ap_num(&apCount);
        if (apCount == 0)
        {
            BLUFI_INFO("Nothing AP found");
            break;
        }
        wifi_ap_record_t *ap_list = (wifi_ap_record_t *)malloc(sizeof(wifi_ap_record_t) * apCount);
        if (!ap_list)
        {
            BLUFI_ERROR("malloc error, ap_list is NULL");
            break;
        }
        ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(&apCount, ap_list));
        esp_blufi_ap_record_t *blufi_ap_list = (esp_blufi_ap_record_t *)malloc(apCount * sizeof(esp_blufi_ap_record_t));
        if (!blufi_ap_list)
        {
            if (ap_list)
            {
                free(ap_list);
            }
            BLUFI_ERROR("malloc error, blufi_ap_list is NULL");
            break;
        }
        for (int i = 0; i < apCount; ++i)
        {
            blufi_ap_list[i].rssi = ap_list[i].rssi;
            memcpy(blufi_ap_list[i].ssid, ap_list[i].ssid, sizeof(ap_list[i].ssid));
        }

        if (ble_is_connected == true)
        {
            esp_blufi_send_wifi_list(apCount, blufi_ap_list);
        }
        else
        {
            BLUFI_INFO("BLUFI BLE is not connected yet\n");
        }

        esp_wifi_scan_stop();
        free(ap_list);
        free(blufi_ap_list);
        break;
    }
    case WIFI_EVENT_AP_STACONNECTED:
    {
        wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)event_data;
        BLUFI_INFO("station " MACSTR " join, AID=%d", MAC2STR(event->mac), event->aid);
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED:
    {
        wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)event_data;
        BLUFI_INFO("station " MACSTR " leave, AID=%d", MAC2STR(event->mac), event->aid);
        break;
    }

    default:
        break;
    }
    return;
}

static void initialise_wifi(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    assert(sta_netif);
    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    assert(ap_netif);
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &ip_event_handler, NULL));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    // Load existing STA config (do not apply default immediately)
    wifi_config_t existing_cfg;
    memset(&existing_cfg, 0, sizeof(existing_cfg));
    if (esp_wifi_get_config(WIFI_IF_STA, &existing_cfg) == ESP_OK) {
        memcpy(&sta_config, &existing_cfg, sizeof(wifi_config_t));
    } else {
        memset(&sta_config, 0, sizeof(sta_config));
    }
    example_record_wifi_conn_info(EXAMPLE_INVALID_RSSI, EXAMPLE_INVALID_REASON);
    ESP_ERROR_CHECK(esp_wifi_start());

    // After boot, if still not connected within 10s, try default Wi-Fi
    if (xTaskCreate(default_wifi_attempt_task, "default_wifi_attempt", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create default WiFi attempt task");
    }
}

static esp_blufi_callbacks_t example_callbacks = {
    .event_cb = app_blufi_event_callback,
    .negotiate_data_handler = blufi_dh_negotiate_data_handler,
    .encrypt_func = blufi_aes_encrypt,
    .decrypt_func = blufi_aes_decrypt,
    .checksum_func = blufi_crc_checksum,
};

static void example_event_callback(esp_blufi_cb_event_t event, esp_blufi_cb_param_t *param)
{
    /* actually, should post to blufi_task handle the procedure,
     * now, as a example, we do it more simply */
    switch (event)
    {
    case ESP_BLUFI_EVENT_INIT_FINISH:
        BLUFI_INFO("BLUFI init finish\n");
        esp_blufi_adv_start();
        break;
    case ESP_BLUFI_EVENT_DEINIT_FINISH:
        BLUFI_INFO("BLUFI deinit finish\n");
        break;
    case ESP_BLUFI_EVENT_BLE_CONNECT:
        BLUFI_INFO("BLUFI ble connect\n");
        ble_is_connected = true;
        esp_blufi_adv_stop();
        blufi_security_init();
        break;
    case ESP_BLUFI_EVENT_BLE_DISCONNECT:
        BLUFI_INFO("BLUFI ble disconnect\n");
        ble_is_connected = false;
        blufi_security_deinit();
        esp_blufi_adv_start();
        break;
    case ESP_BLUFI_EVENT_SET_WIFI_OPMODE:
        if (ota_is_in_progress() || device_is_ota_output_locked()) {
            BLUFI_INFO("Reject BLUFI set Wi-Fi opmode while OTA is active\n");
            esp_blufi_send_error_info(ESP_BLUFI_MSG_STATE_ERROR);
            break;
        }
        BLUFI_INFO("BLUFI Set WIFI opmode %d\n", param->wifi_mode.op_mode);
        ESP_ERROR_CHECK(esp_wifi_set_mode(param->wifi_mode.op_mode));
        break;
    case ESP_BLUFI_EVENT_REQ_CONNECT_TO_AP:
        if (ota_is_in_progress() || device_is_ota_output_locked()) {
            BLUFI_INFO("Reject BLUFI Wi-Fi connect while OTA is active\n");
            esp_blufi_send_error_info(ESP_BLUFI_MSG_STATE_ERROR);
            break;
        }
        BLUFI_INFO("BLUFI requset wifi connect to AP\n");
        /* there is no wifi callback when the device has already connected to this wifi
        so disconnect wifi before connection.
        */
        esp_wifi_disconnect();
        example_wifi_connect();
        break;
    case ESP_BLUFI_EVENT_REQ_DISCONNECT_FROM_AP:
        if (ota_is_in_progress() || device_is_ota_output_locked()) {
            BLUFI_INFO("Reject BLUFI Wi-Fi disconnect while OTA is active\n");
            esp_blufi_send_error_info(ESP_BLUFI_MSG_STATE_ERROR);
            break;
        }
        BLUFI_INFO("BLUFI requset wifi disconnect from AP\n");
        gl_sta_manual_disconnect = true;
        esp_wifi_disconnect();
        break;
    case ESP_BLUFI_EVENT_REPORT_ERROR:
        BLUFI_ERROR("BLUFI report error, error code %d\n", param->report_error.state);
        esp_blufi_send_error_info(param->report_error.state);
        break;
    case ESP_BLUFI_EVENT_GET_WIFI_STATUS:
    {
        wifi_mode_t mode;
        esp_blufi_extra_info_t info;

        esp_wifi_get_mode(&mode);

        if (gl_sta_connected)
        {
            memset(&info, 0, sizeof(esp_blufi_extra_info_t));
            memcpy(info.sta_bssid, gl_sta_bssid, 6);
            info.sta_bssid_set = true;
            info.sta_ssid = gl_sta_ssid;
            info.sta_ssid_len = gl_sta_ssid_len;
            esp_blufi_send_wifi_conn_report(mode, gl_sta_got_ip ? ESP_BLUFI_STA_CONN_SUCCESS : ESP_BLUFI_STA_NO_IP, softap_get_current_connection_number(), &info);
        }
        else if (gl_sta_is_connecting)
        {
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONNECTING, softap_get_current_connection_number(), &gl_sta_conn_info);
        }
        else
        {
            esp_blufi_send_wifi_conn_report(mode, ESP_BLUFI_STA_CONN_FAIL, softap_get_current_connection_number(), &gl_sta_conn_info);
        }
        BLUFI_INFO("BLUFI get wifi status from AP\n");

        break;
    }
    case ESP_BLUFI_EVENT_RECV_SLAVE_DISCONNECT_BLE:
        BLUFI_INFO("blufi close a gatt connection");
        esp_blufi_disconnect();
        break;
    case ESP_BLUFI_EVENT_DEAUTHENTICATE_STA:
        /* TODO */
        break;
    case ESP_BLUFI_EVENT_RECV_STA_BSSID:
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
        memcpy(sta_config.sta.bssid, param->sta_bssid.bssid, 6);
        sta_config.sta.bssid_set = 1;
        esp_wifi_set_config(WIFI_IF_STA, &sta_config);
        BLUFI_INFO("Recv STA BSSID %s\n", sta_config.sta.ssid);
        break;
    case ESP_BLUFI_EVENT_RECV_STA_SSID:
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
        strncpy((char *)sta_config.sta.ssid, (char *)param->sta_ssid.ssid, param->sta_ssid.ssid_len);
        sta_config.sta.ssid[param->sta_ssid.ssid_len] = '\0';
        esp_wifi_set_config(WIFI_IF_STA, &sta_config);
        BLUFI_INFO("Recv STA SSID %s\n", sta_config.sta.ssid);
        break;
    case ESP_BLUFI_EVENT_RECV_STA_PASSWD:
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
        strncpy((char *)sta_config.sta.password, (char *)param->sta_passwd.passwd, param->sta_passwd.passwd_len);
        sta_config.sta.password[param->sta_passwd.passwd_len] = '\0';
        esp_wifi_set_config(WIFI_IF_STA, &sta_config);
        BLUFI_INFO("Recv STA PASSWORD %s\n", sta_config.sta.password);
        break;
    case ESP_BLUFI_EVENT_RECV_SOFTAP_SSID:
        strncpy((char *)ap_config.ap.ssid, (char *)param->softap_ssid.ssid, param->softap_ssid.ssid_len);
        ap_config.ap.ssid[param->softap_ssid.ssid_len] = '\0';
        ap_config.ap.ssid_len = param->softap_ssid.ssid_len;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP SSID %s, ssid len %d\n", ap_config.ap.ssid, ap_config.ap.ssid_len);
        break;
    case ESP_BLUFI_EVENT_RECV_SOFTAP_PASSWD:
        strncpy((char *)ap_config.ap.password, (char *)param->softap_passwd.passwd, param->softap_passwd.passwd_len);
        ap_config.ap.password[param->softap_passwd.passwd_len] = '\0';
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP PASSWORD %s len = %d\n", ap_config.ap.password, param->softap_passwd.passwd_len);
        break;
    case ESP_BLUFI_EVENT_RECV_SOFTAP_MAX_CONN_NUM:
        if (param->softap_max_conn_num.max_conn_num > 4)
        {
            return;
        }
        ap_config.ap.max_connection = param->softap_max_conn_num.max_conn_num;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP MAX CONN NUM %d\n", ap_config.ap.max_connection);
        break;
    case ESP_BLUFI_EVENT_RECV_SOFTAP_AUTH_MODE:
        if (param->softap_auth_mode.auth_mode >= WIFI_AUTH_MAX)
        {
            return;
        }
        ap_config.ap.authmode = param->softap_auth_mode.auth_mode;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP AUTH MODE %d\n", ap_config.ap.authmode);
        break;
    case ESP_BLUFI_EVENT_RECV_SOFTAP_CHANNEL:
        if (param->softap_channel.channel > 13)
        {
            return;
        }
        ap_config.ap.channel = param->softap_channel.channel;
        esp_wifi_set_config(WIFI_IF_AP, &ap_config);
        BLUFI_INFO("Recv SOFTAP CHANNEL %d\n", ap_config.ap.channel);
        break;
    case ESP_BLUFI_EVENT_GET_WIFI_LIST:
    {
        wifi_scan_config_t scanConf = {
            .ssid = NULL,
            .bssid = NULL,
            .channel = 0,
            .show_hidden = false};
        esp_err_t ret = esp_wifi_scan_start(&scanConf, true);
        if (ret != ESP_OK)
        {
            esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
        }
        break;
    }
    case ESP_BLUFI_EVENT_RECV_CUSTOM_DATA:
        BLUFI_INFO("Recv Custom Data %" PRIu32 "\n", param->custom_data.data_len);
        esp_log_buffer_hex("Custom Data", param->custom_data.data, param->custom_data.data_len);
        break;
    case ESP_BLUFI_EVENT_RECV_USERNAME:
        /* Not handle currently */
        break;
    case ESP_BLUFI_EVENT_RECV_CA_CERT:
        /* Not handle currently */
        break;
    case ESP_BLUFI_EVENT_RECV_CLIENT_CERT:
        /* Not handle currently */
        break;
    case ESP_BLUFI_EVENT_RECV_SERVER_CERT:
        /* Not handle currently */
        break;
    case ESP_BLUFI_EVENT_RECV_CLIENT_PRIV_KEY:
        /* Not handle currently */
        break;
        ;
    case ESP_BLUFI_EVENT_RECV_SERVER_PRIV_KEY:
        /* Not handle currently */
        break;
    default:
        break;
    }
}



void app_main(void)
{
    esp_err_t ret;

    // get mac
    get_mac_address();

    // Initialize NVS
    ESP_LOGI(TAG, "Initializing NVS");

    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_LOGI(TAG, "NVS initialized");

    device_init();
    ret = device_serial_debug_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Serial debug initialization failed: %s", esp_err_to_name(ret));
    }

    initialise_wifi();
    ESP_LOGI(TAG, "WiFi initialized");

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));
    ESP_LOGI(TAG, "Bluetooth controller memory released");

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret)
    {
        BLUFI_ERROR("%s initialize bt controller failed: %s\n", __func__, esp_err_to_name(ret));
    }
    ESP_LOGI(TAG, "Bluetooth controller initialized");

    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret)
    {
        BLUFI_ERROR("%s enable bt controller failed: %s\n", __func__, esp_err_to_name(ret));
        return;
    }
    ESP_LOGI(TAG, "Bluetooth controller enabled");


    ret = esp_blufi_host_and_cb_init(&example_callbacks);
    if (ret)
    {
        BLUFI_ERROR("%s initialise failed: %s\n", __func__, esp_err_to_name(ret));
        return;
    }

    BLUFI_INFO("BLUFI VERSION %04x\n", esp_blufi_get_version());

    device_ble_service_init();
    bool deferred_release = false;
    _lock_acquire(&s_ble_mode_lock);
    s_ble_runtime_ready = true;
    deferred_release = s_ble_release_pending;
    _lock_release(&s_ble_mode_lock);
    if (deferred_release) {
        app_release_ble_resources("deferred mqtt connected");
    }

    while (1)
    {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
    
    
}
