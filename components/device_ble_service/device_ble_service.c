#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/lock.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gatts_api.h"
#include "esp_bt_defs.h"
#include "esp_bt_main.h"
#include "device_ble_service.h"
#include "ble_ota.h"
#include "device_common.h"
#include "base_device.h"
#include "device_identity.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "ota_update.h"
#include "smqtt.h"

#define TAG "DEVICE_BLE"

#define SERVICE_UUID        0x00FF
#define CHAR_UUID           0xFF01
#define MODE_CHAR_UUID      0xFF02
#define COMMAND_CHAR_UUID   0xFF03
#define IDENTITY_CHAR_UUID  0xFF04
#define OTA_CTRL_CHAR_UUID  0xFF05
#define OTA_DATA_CHAR_UUID  0xFF06
#define APP_ID              1
#define BLE_MESSAGE_MAX_LEN 256
#define BLE_DEFAULT_MTU      23
#define BOOT_HEALTH_DELAY_US (5ULL * 1000000ULL)

static _lock_t s_state_lock;
static int s_writing_prop_index = -1;
static TaskHandle_t s_writing_prop_task = NULL;
static esp_gatts_attr_db_t *gatt_db = NULL;
static uint16_t *handle_table = NULL;
static int total_attr_count = 0;
static esp_gatt_if_t s_gatts_if = ESP_GATT_IF_NONE;
static int conn_id_last = -1;
static bool s_service_running;
static bool s_connected;
static int s_conn_id = -1;
static uint32_t s_conn_gen = 0;
static uint16_t s_mtu = BLE_DEFAULT_MTU;
static esp_bd_addr_t s_remote_bda;
static bool s_has_remote_bda;
static uint8_t s_tx_phy;
static uint8_t s_rx_phy;
static uint16_t s_conn_interval;
static uint16_t s_dle_tx_len;
static uint8_t s_ota_ctrl_value[BLE_OTA_CTRL_MAX_LEN];
static uint8_t s_ota_ctrl_cccd[2];
static bool s_ota_ctrl_notify_enabled;
static uint8_t s_ota_ctrl_prep_buf[BLE_OTA_CTRL_MAX_LEN];
static uint16_t s_ota_ctrl_prep_len = 0;
static bool s_ota_ctrl_prep_active = false;
static uint32_t s_ota_ctrl_prep_conn_gen = 0;
static esp_timer_handle_t boot_health_timer;
extern device_property_t *device_properties[];
extern int device_properties_num;
static int *prop_value_index = NULL;
static int *prop_cccd_index = NULL;
static uint8_t **prop_value_buf = NULL;
static uint16_t *prop_value_len = NULL;
static uint8_t **prop_cccd_buf = NULL;
static uint8_t *prop_notify_enabled = NULL;
static uint16_t *prop_uuid16_arr = NULL;
static uint8_t *prop_char_props_arr = NULL;
static bool s_ble_service_started = false;
static uint8_t s_message_value[BLE_MESSAGE_MAX_LEN] = {0};
static uint16_t s_message_value_len = 0;
static uint8_t s_message_cccd[2] = {0};
static uint8_t s_message_notify_enabled = 0;
static uint8_t s_identity_value[DEVICE_IDENTITY_JSON_MAX_LEN] = {0};
static uint16_t s_identity_value_len = 0;

static const uint16_t primary_service_uuid = ESP_GATT_UUID_PRI_SERVICE;
static const uint16_t character_declaration_uuid = ESP_GATT_UUID_CHAR_DECLARE;
static const uint16_t cccd_uuid = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
static const uint8_t char_prop_read_notify = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_NOTIFY;
static const uint8_t char_prop_read = ESP_GATT_CHAR_PROP_BIT_READ;
static const uint8_t char_prop_write = ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_WRITE_NR;
static const uint8_t char_prop_write_notify = ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_NOTIFY;
static const uint16_t service_uuid = SERVICE_UUID;
static const uint16_t char_uuid = CHAR_UUID;
static const uint16_t mode_char_uuid = MODE_CHAR_UUID;
static uint8_t mode_value[1] = {0x00};
static const uint16_t command_char_uuid = COMMAND_CHAR_UUID;
static uint8_t command_value[BLE_MESSAGE_MAX_LEN] = {0};
static const uint16_t identity_char_uuid = IDENTITY_CHAR_UUID;
static const uint16_t ota_ctrl_char_uuid = OTA_CTRL_CHAR_UUID;
static const uint16_t ota_data_char_uuid = OTA_DATA_CHAR_UUID;

enum {
    IDX_SERVICE = 0,
    IDX_MESSAGE_CHAR,
    IDX_MESSAGE_VAL,
    IDX_MESSAGE_CCCD,
    IDX_MODE_CHAR,
    IDX_MODE_VAL,
    IDX_COMMAND_CHAR,
    IDX_COMMAND_VAL,
    IDX_IDENTITY_CHAR,
    IDX_IDENTITY_VAL,
    IDX_OTA_CTRL_CHAR,
    IDX_OTA_CTRL_VAL,
    IDX_OTA_CTRL_CCCD,
    IDX_OTA_DATA_CHAR,
    IDX_OTA_DATA_VAL,
    IDX_BASE_ATTR_COUNT,
};
_Static_assert(IDX_BASE_ATTR_COUNT == DEVICE_BLE_BASE_ATTR_COUNT,
               "DEVICE_BLE_BASE_ATTR_COUNT must match base GATT attribute table");

static void serialize_property_locked(int i)
{
    device_property_t *p = device_properties[i];
    if (p->value_type == PROPERTY_TYPE_INT) {
        int v = p->value.int_value;
        prop_value_buf[i][0] = (uint8_t)(v & 0xFF);
        prop_value_buf[i][1] = (uint8_t)((v >> 8) & 0xFF);
        prop_value_buf[i][2] = (uint8_t)((v >> 16) & 0xFF);
        prop_value_buf[i][3] = (uint8_t)((v >> 24) & 0xFF);
        prop_value_len[i] = 4;
    } else if (p->value_type == PROPERTY_TYPE_FLOAT) {
        float f = p->value.float_value;
        memcpy(prop_value_buf[i], &f, 4);
        prop_value_len[i] = 4;
    } else {
        uint16_t l = strnlen(p->value.string_value, PROPERTY_VALUE_MAX);
        memcpy(prop_value_buf[i], p->value.string_value, l);
        prop_value_len[i] = l;
    }
}

static void free_gatt_table_locked(void)
{
    for (int i = 0; i < device_properties_num; i++) {
        free(prop_value_buf ? prop_value_buf[i] : NULL);
        free(prop_cccd_buf ? prop_cccd_buf[i] : NULL);
    }
    free(gatt_db);
    free(handle_table);
    free(prop_value_index);
    free(prop_cccd_index);
    free(prop_value_buf);
    free(prop_cccd_buf);
    free(prop_value_len);
    free(prop_notify_enabled);
    free(prop_uuid16_arr);
    free(prop_char_props_arr);

    gatt_db = NULL;
    handle_table = NULL;
    prop_value_index = NULL;
    prop_cccd_index = NULL;
    prop_value_buf = NULL;
    prop_cccd_buf = NULL;
    prop_value_len = NULL;
    prop_notify_enabled = NULL;
    prop_uuid16_arr = NULL;
    prop_char_props_arr = NULL;
    total_attr_count = 0;
}

static esp_err_t build_gatt_table(void) {
    total_attr_count = IDX_BASE_ATTR_COUNT;
    for (int i = 0; i < device_properties_num; i++) {
        device_property_t *p = device_properties[i];
        if (p->readable || p->writeable) {
            total_attr_count += 3 + (p->readable ? 1 : 0);
        }
    }
    gatt_db = calloc(total_attr_count, sizeof(*gatt_db));
    handle_table = calloc(total_attr_count, sizeof(*handle_table));
    if (!gatt_db || !handle_table) {
        goto no_mem;
    }
    if (device_properties_num > 0) {
        size_t count = device_properties_num;
        prop_value_index = malloc(count * sizeof(*prop_value_index));
        prop_cccd_index = malloc(count * sizeof(*prop_cccd_index));
        prop_value_buf = calloc(count, sizeof(*prop_value_buf));
        prop_cccd_buf = calloc(count, sizeof(*prop_cccd_buf));
        prop_value_len = calloc(count, sizeof(*prop_value_len));
        prop_notify_enabled = calloc(count, sizeof(*prop_notify_enabled));
        prop_uuid16_arr = malloc(count * sizeof(*prop_uuid16_arr));
        prop_char_props_arr = calloc(count, sizeof(*prop_char_props_arr));
        if (!prop_value_index || !prop_cccd_index || !prop_value_buf || !prop_cccd_buf ||
            !prop_value_len || !prop_notify_enabled || !prop_uuid16_arr || !prop_char_props_arr) {
            goto no_mem;
        }
    }
    for (int i = 0; i < device_properties_num; i++) {
        prop_value_index[i] = -1;
        prop_cccd_index[i] = -1;
        prop_uuid16_arr[i] = (uint16_t)(0xFF10 + i);
    }

    int idx = 0;
    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&primary_service_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(uint16_t);
    gatt_db[idx].att_desc.length = sizeof(service_uuid);
    gatt_db[idx].att_desc.value = (uint8_t *)&service_uuid;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&character_declaration_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(uint8_t);
    gatt_db[idx].att_desc.length = sizeof(char_prop_read_notify);
    gatt_db[idx].att_desc.value = (uint8_t *)&char_prop_read_notify;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&char_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = BLE_MESSAGE_MAX_LEN;
    gatt_db[idx].att_desc.length = s_message_value_len;
    gatt_db[idx].att_desc.value = s_message_value;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&cccd_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE;
    gatt_db[idx].att_desc.max_length = sizeof(s_message_cccd);
    gatt_db[idx].att_desc.length = sizeof(s_message_cccd);
    gatt_db[idx].att_desc.value = s_message_cccd;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&character_declaration_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(uint8_t);
    gatt_db[idx].att_desc.length = sizeof(char_prop_write);
    gatt_db[idx].att_desc.value = (uint8_t *)&char_prop_write;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&mode_char_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_WRITE;
    gatt_db[idx].att_desc.max_length = sizeof(mode_value);
    gatt_db[idx].att_desc.length = sizeof(mode_value);
    gatt_db[idx].att_desc.value = (uint8_t *)mode_value;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&character_declaration_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(uint8_t);
    gatt_db[idx].att_desc.length = sizeof(char_prop_write);
    gatt_db[idx].att_desc.value = (uint8_t *)&char_prop_write;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&command_char_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_WRITE;
    gatt_db[idx].att_desc.max_length = BLE_MESSAGE_MAX_LEN;
    gatt_db[idx].att_desc.length = 0;
    gatt_db[idx].att_desc.value = command_value;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&character_declaration_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(uint8_t);
    gatt_db[idx].att_desc.length = sizeof(char_prop_read);
    gatt_db[idx].att_desc.value = (uint8_t *)&char_prop_read;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&identity_char_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(s_identity_value);
    gatt_db[idx].att_desc.length = s_identity_value_len;
    gatt_db[idx].att_desc.value = s_identity_value;
    idx++;

    // 0xFF05 OTA Control: WRITE | NOTIFY + CCCD 0x2902, max_len 64
    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&character_declaration_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(uint8_t);
    gatt_db[idx].att_desc.length = sizeof(char_prop_write_notify);
    gatt_db[idx].att_desc.value = (uint8_t *)&char_prop_write_notify;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&ota_ctrl_char_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_WRITE;
    gatt_db[idx].att_desc.max_length = BLE_OTA_CTRL_MAX_LEN;
    gatt_db[idx].att_desc.length = 0;
    gatt_db[idx].att_desc.value = s_ota_ctrl_value;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&cccd_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE;
    gatt_db[idx].att_desc.max_length = sizeof(s_ota_ctrl_cccd);
    gatt_db[idx].att_desc.length = sizeof(s_ota_ctrl_cccd);
    gatt_db[idx].att_desc.value = s_ota_ctrl_cccd;
    idx++;

    // 0xFF06 OTA Data: WRITE_NR | WRITE, max_len 512
    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&character_declaration_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
    gatt_db[idx].att_desc.max_length = sizeof(uint8_t);
    gatt_db[idx].att_desc.length = sizeof(char_prop_write);
    gatt_db[idx].att_desc.value = (uint8_t *)&char_prop_write;
    idx++;

    gatt_db[idx].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
    gatt_db[idx].att_desc.uuid_p = (uint8_t *)&ota_data_char_uuid;
    gatt_db[idx].att_desc.perm = ESP_GATT_PERM_WRITE;
    gatt_db[idx].att_desc.max_length = BLE_OTA_DATA_MAX_LEN;
    gatt_db[idx].att_desc.length = 0;
    gatt_db[idx].att_desc.value = NULL;
    idx++;

    for (int i = 0; i < device_properties_num; i++) {
        device_property_t *p = device_properties[i];
        if (!(p->readable || p->writeable)) continue;
        uint8_t props = 0;
        if (p->readable) props |= ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_NOTIFY;
        if (p->writeable) props |= ESP_GATT_CHAR_PROP_BIT_WRITE;
        prop_char_props_arr[i] = props;

        gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
        gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
        gatt_db[idx].att_desc.uuid_p = (uint8_t *)&character_declaration_uuid;
        gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
        gatt_db[idx].att_desc.max_length = sizeof(uint8_t);
        gatt_db[idx].att_desc.length = sizeof(uint8_t);
        gatt_db[idx].att_desc.value = &prop_char_props_arr[i];
        idx++;

        uint16_t perm = 0;
        if (p->readable) perm |= ESP_GATT_PERM_READ;
        if (p->writeable) perm |= ESP_GATT_PERM_WRITE;

        bool numeric = p->value_type == PROPERTY_TYPE_INT || p->value_type == PROPERTY_TYPE_FLOAT;
        uint16_t maxlen = numeric ? 4 : PROPERTY_VALUE_MAX;
        uint16_t curlen = numeric ? 4 : strnlen(p->value.string_value, PROPERTY_VALUE_MAX);
        prop_value_buf[i] = malloc(maxlen);
        if (!prop_value_buf[i]) {
            goto no_mem;
        }
        if (p->value_type == PROPERTY_TYPE_INT) {
            int v = p->value.int_value;
            prop_value_buf[i][0] = (uint8_t)(v & 0xFF);
            prop_value_buf[i][1] = (uint8_t)((v >> 8) & 0xFF);
            prop_value_buf[i][2] = (uint8_t)((v >> 16) & 0xFF);
            prop_value_buf[i][3] = (uint8_t)((v >> 24) & 0xFF);
        } else if (p->value_type == PROPERTY_TYPE_FLOAT) {
            float f = p->value.float_value;
            memcpy(prop_value_buf[i], &f, 4);
        } else {
            memcpy(prop_value_buf[i], p->value.string_value, curlen);
        }
        prop_value_len[i] = curlen;

        gatt_db[idx].attr_control.auto_rsp = p->writeable ? ESP_GATT_RSP_BY_APP : ESP_GATT_AUTO_RSP;
        gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
        gatt_db[idx].att_desc.uuid_p = (uint8_t *)&prop_uuid16_arr[i];
        gatt_db[idx].att_desc.perm = perm;
        gatt_db[idx].att_desc.max_length = maxlen;
        gatt_db[idx].att_desc.length = curlen;
        gatt_db[idx].att_desc.value = prop_value_buf[i];
        prop_value_index[i] = idx;
        idx++;

        if (p->readable) {
            prop_cccd_buf[i] = calloc(2, sizeof(**prop_cccd_buf));
            if (!prop_cccd_buf[i]) {
                goto no_mem;
            }
            gatt_db[idx].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
            gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
            gatt_db[idx].att_desc.uuid_p = (uint8_t *)&cccd_uuid;
            gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE;
            gatt_db[idx].att_desc.max_length = 2;
            gatt_db[idx].att_desc.length = 2;
            gatt_db[idx].att_desc.value = prop_cccd_buf[i];
            prop_cccd_index[i] = idx;
            idx++;
        }

        static const uint16_t user_desc_uuid = ESP_GATT_UUID_CHAR_DESCRIPTION;
        gatt_db[idx].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
        gatt_db[idx].att_desc.uuid_length = ESP_UUID_LEN_16;
        gatt_db[idx].att_desc.uuid_p = (uint8_t *)&user_desc_uuid;
        gatt_db[idx].att_desc.perm = ESP_GATT_PERM_READ;
        gatt_db[idx].att_desc.max_length = PROPERTY_VALUE_MAX;
        gatt_db[idx].att_desc.length = strlen(p->name);
        gatt_db[idx].att_desc.value = (uint8_t *)p->name;
        idx++;
    }
    return ESP_OK;

no_mem:
    free_gatt_table_locked();
    return ESP_ERR_NO_MEM;
}

static void reset_ota_ctrl_prepare_locked(void)
{
    s_ota_ctrl_prep_active = false;
    s_ota_ctrl_prep_len = 0;
    s_ota_ctrl_prep_conn_gen = 0;
}

// Caller holds s_state_lock. CCCDs are managed per connection in RAM.
static void reset_connection_locked(void)
{
    s_connected = false;
    s_conn_id = conn_id_last = -1;
    s_mtu = BLE_DEFAULT_MTU;
    s_has_remote_bda = false;
    memset(s_remote_bda, 0, sizeof(s_remote_bda));
    s_tx_phy = s_rx_phy = 0;
    s_conn_interval = s_dle_tx_len = 0;
    s_ota_ctrl_notify_enabled = false;
    s_message_notify_enabled = false;
    memset(s_ota_ctrl_cccd, 0, sizeof(s_ota_ctrl_cccd));
    memset(s_message_cccd, 0, sizeof(s_message_cccd));
    reset_ota_ctrl_prepare_locked();
    memset(s_ota_ctrl_prep_buf, 0, sizeof(s_ota_ctrl_prep_buf));
    if (prop_notify_enabled) {
        memset(prop_notify_enabled, 0, device_properties_num * sizeof(*prop_notify_enabled));
        for (int i = 0; i < device_properties_num; ++i) {
            uint8_t *cccd = prop_cccd_buf[i];
            if (cccd) {
                cccd[0] = cccd[1] = 0;
            }
        }
    }
}

// Only call with a live handle table and s_state_lock held.
static uint8_t *find_cccd_locked(uint16_t handle, int *property_index)
{
    if (handle == handle_table[IDX_OTA_CTRL_CCCD]) {
        return s_ota_ctrl_cccd;
    }
    if (handle == handle_table[IDX_MESSAGE_CCCD]) {
        return s_message_cccd;
    }
    for (int i = 0; i < device_properties_num; ++i) {
        if (prop_cccd_index[i] >= 0 && handle == handle_table[prop_cccd_index[i]]) {
            if (property_index) {
                *property_index = i;
            }
            return prop_cccd_buf[i];
        }
    }
    return NULL;
}

static void store_cccd_locked(uint8_t *cccd, int property_index, const uint8_t *value)
{
    memcpy(cccd, value, 2);
    uint16_t cfg = cccd[0] | (cccd[1] << 8);
    if (cccd == s_ota_ctrl_cccd) {
        s_ota_ctrl_notify_enabled = (cfg & 1U) != 0;
    } else if (cccd == s_message_cccd) {
        s_message_notify_enabled = cfg == 1;
    } else if (property_index >= 0) {
        prop_notify_enabled[property_index] = cfg == 1;
    }
}

static void handle_attr_read(esp_gatt_if_t gatts_if, const esp_ble_gatts_cb_param_t *param)
{
    esp_gatt_rsp_t rsp = {0};
    esp_gatt_status_t status = ESP_GATT_BUSY;
    bool handled = false;
    _lock_acquire(&s_state_lock);
    uint8_t *cccd = handle_table ? find_cccd_locked(param->read.handle, NULL) : NULL;
    if (cccd) {
        handled = true;
        if (s_service_running && s_connected && s_conn_id == param->read.conn_id) {
            uint16_t offset = param->read.offset;
            if (offset > 2) {
                status = ESP_GATT_INVALID_OFFSET;
            } else {
                status = ESP_GATT_OK;
                rsp.attr_value.handle = param->read.handle;
                rsp.attr_value.offset = offset;
                rsp.attr_value.len = 2 - offset;
                memcpy(rsp.attr_value.value, cccd + offset, rsp.attr_value.len);
            }
        }
    } else if (handle_table && prop_value_index && prop_value_buf && prop_value_len) {
        for (int i = 0; i < device_properties_num; ++i) {
            if (prop_value_index[i] >= 0 &&
                handle_table[prop_value_index[i]] == param->read.handle &&
                device_properties[i]->writeable) {
                handled = true;
                if (s_service_running && s_connected && s_conn_id == param->read.conn_id) {
                    uint16_t offset = param->read.offset;
                    if (offset == 0) {
                        serialize_property_locked(i);
                    }
                    uint16_t total_len = prop_value_len[i];
                    if (offset > total_len) {
                        status = ESP_GATT_INVALID_OFFSET;
                    } else {
                        uint16_t rem = total_len - offset;
                        uint16_t max_chunk = (s_mtu > 1) ? (uint16_t)(s_mtu - 1) : (uint16_t)(BLE_DEFAULT_MTU - 1);
                        if (rem > max_chunk) {
                            rem = max_chunk;
                        }
                        if (rem > sizeof(rsp.attr_value.value)) {
                            rem = sizeof(rsp.attr_value.value);
                        }
                        status = ESP_GATT_OK;
                        rsp.attr_value.handle = param->read.handle;
                        rsp.attr_value.offset = offset;
                        rsp.attr_value.len = rem;
                        if (rem > 0) {
                            memcpy(rsp.attr_value.value, prop_value_buf[i] + offset, rem);
                        }
                    }
                }
                break;
            }
        }
    }
    _lock_release(&s_state_lock);
    if (handled && param->read.need_rsp) {
        esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id,
                                   status, status == ESP_GATT_OK ? &rsp : NULL);
    }
}

static esp_gatt_status_t prepare_ota_ctrl_locked(const esp_ble_gatts_cb_param_t *param,
                                                 bool active, uint32_t conn_gen)
{
    const uint16_t offset = param->write.offset;
    const uint16_t len = param->write.len;
    esp_gatt_status_t status = ESP_GATT_OK;
    bool same_prep = s_ota_ctrl_prep_active && s_ota_ctrl_prep_conn_gen == conn_gen;
    if (!active) {
        status = ESP_GATT_BUSY;
    } else if (offset > BLE_OTA_CTRL_MAX_LEN || len > BLE_OTA_CTRL_MAX_LEN - offset) {
        status = ESP_GATT_INVALID_ATTR_LEN;
    } else if (offset != (same_prep ? s_ota_ctrl_prep_len : 0)) {
        status = ESP_GATT_INVALID_OFFSET;
    }
    if (status != ESP_GATT_OK) {
        reset_ota_ctrl_prepare_locked();
        return status;
    }

    s_ota_ctrl_prep_active = true;
    s_ota_ctrl_prep_conn_gen = conn_gen;
    if (len > 0) {
        memcpy(s_ota_ctrl_prep_buf + offset, param->write.value, len);
    }
    s_ota_ctrl_prep_len = offset + len;
    return ESP_GATT_OK;
}

static void respond_ota_ctrl_prepare(esp_gatt_if_t gatts_if, const esp_ble_gatts_cb_param_t *param,
                                     esp_gatt_status_t status)
{
    esp_gatt_rsp_t rsp = {0};
    if (status == ESP_GATT_OK) {
        rsp.attr_value.handle = param->write.handle;
        rsp.attr_value.offset = param->write.offset;
        rsp.attr_value.len = param->write.len;
        if (param->write.len > 0) {
            memcpy(rsp.attr_value.value, param->write.value, param->write.len);
        }
    }
    esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, status,
                               status == ESP_GATT_OK ? &rsp : NULL);
}

static void handle_ota_ctrl_execute(esp_gatt_if_t gatts_if, const esp_ble_gatts_cb_param_t *param)
{
    uint8_t buf[BLE_OTA_CTRL_MAX_LEN];
    uint16_t len = 0;
    _lock_acquire(&s_state_lock);
    bool active = s_service_running && s_connected && s_conn_id == param->exec_write.conn_id;
    uint32_t conn_gen = active ? s_conn_gen : 0;
    bool had_prep = active && s_ota_ctrl_prep_active && s_ota_ctrl_prep_conn_gen == conn_gen;
    if (had_prep) {
        len = s_ota_ctrl_prep_len;
        memcpy(buf, s_ota_ctrl_prep_buf, len);
    }
    reset_ota_ctrl_prepare_locked();
    _lock_release(&s_state_lock);

    esp_gatt_status_t status = ESP_GATT_REQ_NOT_SUPPORTED;
    bool execute = param->exec_write.exec_write_flag == ESP_GATT_PREP_WRITE_EXEC;
    if (param->exec_write.exec_write_flag == ESP_GATT_PREP_WRITE_CANCEL) {
        status = ESP_GATT_OK;
    } else if (execute) {
        status = !active ? ESP_GATT_BUSY : !had_prep ? ESP_GATT_INVALID_ATTR_LEN :
                 ble_ota_validate_ctrl_write(buf, len);
    }
    esp_ble_gatts_send_response(gatts_if, param->exec_write.conn_id, param->exec_write.trans_id,
                               status, NULL);
    if (execute && status == ESP_GATT_OK) {
        ble_ota_on_ctrl_write(buf, len, conn_gen);
    }
}

static void confirm_boot_health(void *arg)
{
    (void)arg;
    _lock_acquire(&s_state_lock);
    bool service_ok = s_ble_service_started && s_service_running && handle_table != NULL;
    _lock_release(&s_state_lock);
    if (!service_ok) {
        ESP_LOGW(TAG, "Skip boot health confirmation: GATT service is not running");
        return;
    }
    if (device_first_ready_has_failed()) {
        ESP_LOGW(TAG, "Skip boot health confirmation: device_first_ready failed, keep pending verify for rollback");
        return;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t err = ota_mark_app_valid();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Offline image confirmation failed: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "Boot health check confirmed the image");
        }
    }
}

static esp_err_t start_boot_health_timer_locked(void)
{
    if (boot_health_timer) {
        return ESP_OK;
    }
    const esp_timer_create_args_t args = {
        .callback = confirm_boot_health,
        .name = "boot_health",
    };
    esp_err_t err = esp_timer_create(&args, &boot_health_timer);
    if (err == ESP_OK) {
        err = esp_timer_start_once(boot_health_timer, BOOT_HEALTH_DELAY_US);
        if (err != ESP_OK) {
            esp_timer_delete(boot_health_timer);
            boot_health_timer = NULL;
        }
    }
    return err;
}

void device_ble_service_handle_gap_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    _lock_acquire(&s_state_lock);
    if (!s_service_running || !s_connected) {
        _lock_release(&s_state_lock);
        return;
    }
    switch (event) {
        case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
            if (param->update_conn_params.status == ESP_BT_STATUS_SUCCESS &&
                memcmp(param->update_conn_params.bda, s_remote_bda, sizeof(s_remote_bda)) == 0) {
                s_conn_interval = param->update_conn_params.conn_int;
            }
            break;
        case ESP_GAP_BLE_SET_PKT_LENGTH_COMPLETE_EVT:
            // This completion event has no peer address in ESP-IDF 5.2.3.
            if (param->pkt_data_length_cmpl.status == ESP_BT_STATUS_SUCCESS) {
                s_dle_tx_len = param->pkt_data_length_cmpl.params.tx_len;
            }
            break;
#if (BLE_50_FEATURE_SUPPORT == TRUE)
        case ESP_GAP_BLE_PHY_UPDATE_COMPLETE_EVT:
            if (param->phy_update.status == ESP_BT_STATUS_SUCCESS &&
                memcmp(param->phy_update.bda, s_remote_bda, sizeof(s_remote_bda)) == 0) {
                s_tx_phy = param->phy_update.tx_phy;
                s_rx_phy = param->phy_update.rx_phy;
            }
            break;
        case ESP_GAP_BLE_READ_PHY_COMPLETE_EVT:
            if (param->read_phy.status == ESP_BT_STATUS_SUCCESS &&
                memcmp(param->read_phy.bda, s_remote_bda, sizeof(s_remote_bda)) == 0) {
                s_tx_phy = param->read_phy.tx_phy;
                s_rx_phy = param->read_phy.rx_phy;
            }
            break;
        case ESP_GAP_BLE_SET_PREFERRED_PHY_COMPLETE_EVT:
            ESP_LOGI(TAG, "GAP set preferred PHY status=%d", param->set_perf_phy.status);
            break;
#endif
        default:
            break;
    }
    _lock_release(&s_state_lock);
}

static void gatts_profile_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param) {
    _lock_acquire(&s_state_lock);
    bool own_event = s_ble_service_started &&
                     (event == ESP_GATTS_REG_EVT ? param->reg.app_id == APP_ID : gatts_if == s_gatts_if);
    _lock_release(&s_state_lock);
    if (!own_event) {
        return;
    }
    switch (event) {
        case ESP_GATTS_REG_EVT: {
            ESP_LOGI(TAG, "ESP_GATTS_REG_EVT, app_id = %d", param->reg.app_id);
            if (param->reg.status != ESP_GATT_OK) {
                ESP_LOGE(TAG, "GATT registration failed: 0x%x", param->reg.status);
                break;
            }
            _lock_acquire(&s_state_lock);
            if (!s_ble_service_started || gatt_db) {
                _lock_release(&s_state_lock);
                break;
            }
            s_gatts_if = gatts_if;
            esp_err_t err = build_gatt_table();
            esp_gatts_attr_db_t *db = gatt_db;
            int count = total_attr_count;
            _lock_release(&s_state_lock);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Build GATT table failed: %s", esp_err_to_name(err));
                break;
            }
            // Bluedroid reads the entry payloads until CREAT_ATTR_TAB_EVT.
            // Normal deinit shuts down the host before freeing the table.
            err = esp_ble_gatts_create_attr_tab(db, gatts_if, count, 0);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Submit GATT table failed: %s", esp_err_to_name(err));
                _lock_acquire(&s_state_lock);
                s_service_running = false;
                free_gatt_table_locked();
                _lock_release(&s_state_lock);
            }
            break;
        }
        case ESP_GATTS_CREAT_ATTR_TAB_EVT: {
            ESP_LOGI(TAG, "ESP_GATTS_CREAT_ATTR_TAB_EVT, status = %d, num_handle = %d", param->add_attr_tab.status, param->add_attr_tab.num_handle);
            _lock_acquire(&s_state_lock);
            bool created = handle_table && param->add_attr_tab.status == ESP_GATT_OK &&
                           param->add_attr_tab.num_handle == total_attr_count;
            uint16_t service_handle = 0;
            if (created) {
                memcpy(handle_table, param->add_attr_tab.handles, sizeof(uint16_t) * total_attr_count);
                service_handle = handle_table[IDX_SERVICE];
            } else {
                s_service_running = false;
                free_gatt_table_locked();
            }
            _lock_release(&s_state_lock);
            if (!created) {
                ESP_LOGE(TAG, "Create attribute table failed, error code = %x", param->add_attr_tab.status);
                break;
            }
            esp_err_t err = esp_ble_gatts_start_service(service_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Start GATT service failed: %s", esp_err_to_name(err));
                _lock_acquire(&s_state_lock);
                s_service_running = false;
                free_gatt_table_locked();
                _lock_release(&s_state_lock);
            }
            break;
        }
        case ESP_GATTS_START_EVT: {
            _lock_acquire(&s_state_lock);
            s_service_running = s_ble_service_started && handle_table && param->start.status == ESP_GATT_OK;
            esp_err_t timer_err = s_service_running ? start_boot_health_timer_locked() : ESP_OK;
            if (param->start.status != ESP_GATT_OK) {
                free_gatt_table_locked();
            }
            _lock_release(&s_state_lock);
            if (param->start.status != ESP_GATT_OK) {
                ESP_LOGE(TAG, "GATT service start event failed: 0x%x", param->start.status);
            }
            if (timer_err != ESP_OK) {
                ESP_LOGE(TAG, "Start boot health timer failed: %s", esp_err_to_name(timer_err));
            }
            break;
        }
        case ESP_GATTS_STOP_EVT:
            if (param->stop.status == ESP_GATT_OK) {
                _lock_acquire(&s_state_lock);
                s_service_running = false;
                reset_connection_locked();
                _lock_release(&s_state_lock);
                ble_ota_on_disconnect(0);
            }
            break;
        case ESP_GATTS_CONNECT_EVT: {
            _lock_acquire(&s_state_lock);
            bool accepted = s_ble_service_started && !s_connected;
            if (accepted) {
                reset_connection_locked();
                if (++s_conn_gen == 0) {
                    s_conn_gen = 1;
                }
                s_connected = true;
                s_conn_id = conn_id_last = param->connect.conn_id;
                memcpy(s_remote_bda, param->connect.remote_bda, sizeof(s_remote_bda));
                s_has_remote_bda = true;
                s_conn_interval = param->connect.conn_params.interval;
            }
            _lock_release(&s_state_lock);
#if (BLE_50_FEATURE_SUPPORT == TRUE)
            if (accepted) {
                esp_ble_gap_read_phy(param->connect.remote_bda);
            }
#endif
            break;
        }
        case ESP_GATTS_DISCONNECT_EVT: {
            _lock_acquire(&s_state_lock);
            bool matched = s_connected && s_conn_id == param->disconnect.conn_id;
            uint32_t conn_gen = s_conn_gen;
            if (matched) {
                reset_connection_locked();
            }
            _lock_release(&s_state_lock);
            if (matched) {
                ble_ota_on_disconnect(conn_gen);
            }
            break;
        }
        case ESP_GATTS_MTU_EVT:
            _lock_acquire(&s_state_lock);
            if (s_connected && s_conn_id == param->mtu.conn_id) {
                s_mtu = param->mtu.mtu;
            }
            _lock_release(&s_state_lock);
            break;
        case ESP_GATTS_READ_EVT:
            handle_attr_read(gatts_if, param);
            break;
        case ESP_GATTS_EXEC_WRITE_EVT:
            handle_ota_ctrl_execute(gatts_if, param);
            break;
        case ESP_GATTS_WRITE_EVT: {
            _lock_acquire(&s_state_lock);
            bool active = s_service_running && s_connected && s_conn_id == param->write.conn_id;
            uint32_t conn_gen = active ? s_conn_gen : 0;
            if (handle_table && handle_table[IDX_OTA_DATA_VAL] == param->write.handle) {
                _lock_release(&s_state_lock);
                if (!param->write.need_rsp) {
                    if (active && !param->write.is_prep) {
                        ble_ota_on_data_write(param->write.value, param->write.len, conn_gen);
                    }
                    break;
                }
                esp_gatt_status_t status = ESP_GATT_OK;
                if (param->write.is_prep) {
                    status = ESP_GATT_REQ_NOT_SUPPORTED;
                } else if (!active) {
                    status = ESP_GATT_BUSY;
                } else if (param->write.len <= 4 || param->write.len > BLE_OTA_DATA_MAX_LEN) {
                    status = ESP_GATT_INVALID_ATTR_LEN;
                } else if (!ble_ota_is_active()) {
                    status = ESP_GATT_REQ_NOT_SUPPORTED;
                }
                esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                           param->write.trans_id, status, NULL);
                if (status == ESP_GATT_OK) {
                    ble_ota_on_data_write(param->write.value, param->write.len, conn_gen);
                }
                break;
            }
            if (handle_table && handle_table[IDX_OTA_CTRL_VAL] == param->write.handle) {
                if (param->write.is_prep) {
                    esp_gatt_status_t status = prepare_ota_ctrl_locked(param, active, conn_gen);
                    _lock_release(&s_state_lock);
                    if (param->write.need_rsp) {
                        respond_ota_ctrl_prepare(gatts_if, param, status);
                    }
                    break;
                }
                reset_ota_ctrl_prepare_locked();
                _lock_release(&s_state_lock);
                esp_gatt_status_t status = active ?
                    ble_ota_validate_ctrl_write(param->write.value, param->write.len) : ESP_GATT_BUSY;
                if (param->write.need_rsp) {
                    esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                param->write.trans_id, status, NULL);
                }
                if (status == ESP_GATT_OK) {
                    ble_ota_on_ctrl_write(param->write.value, param->write.len, conn_gen);
                }
                break;
            }
            int property_index = -1;
            uint8_t *cccd = handle_table ? find_cccd_locked(param->write.handle, &property_index) : NULL;
            if (cccd) {
                esp_gatt_status_t status = ESP_GATT_OK;
                if (!active) {
                    status = ESP_GATT_BUSY;
                } else if (param->write.is_prep) {
                    status = ESP_GATT_REQ_NOT_SUPPORTED;
                } else if (param->write.len != 2) {
                    status = ESP_GATT_INVALID_ATTR_LEN;
                } else {
                    store_cccd_locked(cccd, property_index, param->write.value);
                }
                _lock_release(&s_state_lock);
                if (param->write.need_rsp) {
                    esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                               param->write.trans_id, status, NULL);
                }
                break;
            }
            _lock_release(&s_state_lock);
            if (!active) {
                if (param->write.need_rsp) {
                    esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                param->write.trans_id, ESP_GATT_BUSY, NULL);
                }
                break;
            }
            ESP_LOGI(TAG, "ESP_GATTS_WRITE_EVT, conn_id = %d, handle = %d, len = %d", param->write.conn_id, param->write.handle, param->write.len);
            if (handle_table[IDX_MODE_VAL] == param->write.handle) {
                esp_gatt_status_t status = ESP_GATT_OK;
                bool trigger_ready = false;
                if (param->write.is_prep) {
                    status = ESP_GATT_REQ_NOT_SUPPORTED;
                } else if (param->write.len != sizeof(mode_value)) {
                    status = ESP_GATT_INVALID_ATTR_LEN;
                } else if (ota_is_in_progress() || device_is_ota_output_locked() || ble_ota_is_active()) {
                    ESP_LOGW(TAG, "Reject 0xFF02 mode write while OTA is active");
                    status = ESP_GATT_BUSY;
                } else if (!device_ble_try_lock_wifi()) {
                    status = ESP_GATT_BUSY;
                } else {
                    if (ota_is_in_progress() || device_is_ota_output_locked() || ble_ota_is_active()) {
                        ESP_LOGW(TAG, "Reject 0xFF02 mode write while OTA is active");
                        status = ESP_GATT_BUSY;
                    } else {
                        uint8_t v = param->write.value[0];
                        if (v == 0x01) {
                            if (!app_enter_ble_mode()) {
                                ESP_LOGW(TAG, "Reject BLE mode switch: BLE release in progress");
                                status = ESP_GATT_BUSY;
                            } else {
                                mqtt_app_stop();
                                esp_wifi_stop();
                                ESP_LOGI(TAG, "Mode: BLE");
                                trigger_ready = true;
                            }
                        } else if (v == 0x00) {
                            app_enter_wifi_mode();
                            esp_wifi_start();
                            ESP_LOGI(TAG, "Mode: WiFi");
                        }
                    }
                    device_ble_unlock_wifi();
                }
                if (param->write.need_rsp) {
                    esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                param->write.trans_id, status, NULL);
                }
                if (trigger_ready) {
                    esp_err_t ready_err = device_first_ready();
                    if (ready_err != ESP_OK) {
                        ESP_LOGE(TAG, "Device first-ready failed: %s",
                                 esp_err_to_name(ready_err));
                    }
                }
                if (status != ESP_GATT_OK) {
                    break;
                }
            } else if (handle_table[IDX_COMMAND_VAL] == param->write.handle) {
                esp_gatt_status_t status = ESP_GATT_OK;
                if (param->write.is_prep) {
                    status = ESP_GATT_REQ_NOT_SUPPORTED;
                } else if (ota_is_in_progress() || device_is_ota_output_locked() || ble_ota_is_active()) {
                    ESP_LOGW(TAG, "Reject 0xFF03 command write while OTA is active");
                    status = ESP_GATT_BUSY;
                }
                if (param->write.need_rsp) {
                    esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                param->write.trans_id, status, NULL);
                }
                if (status != ESP_GATT_OK) {
                    break;
                }
                ESP_LOGI(TAG, "Received command %d bytes:", param->write.len);
                esp_log_buffer_hex(TAG, param->write.value, param->write.len);
                device_handle_receive("ble", 3, (char *)param->write.value, param->write.len);
            } else {
                bool matched_prop = false;
                for (int i = 0; i < device_properties_num; i++) {
                    if (prop_value_index[i] >= 0 && handle_table[prop_value_index[i]] == param->write.handle) {
                        matched_prop = true;
                        device_property_t *p = device_properties[i];
                        esp_gatt_status_t status = ESP_GATT_OK;
                        cJSON *val = NULL;

                        if (param->write.is_prep) {
                            status = ESP_GATT_REQ_NOT_SUPPORTED;
                        } else if (!p->writeable) {
                            status = ESP_GATT_WRITE_NOT_PERMIT;
                        } else if (ota_is_in_progress() || device_is_ota_output_locked() || ble_ota_is_active()) {
                            ESP_LOGW(TAG, "Reject write to %s while OTA is active", p->name);
                            status = ESP_GATT_BUSY;
                        } else if (p->value_type == PROPERTY_TYPE_INT) {
                            int v = 0;
                            for (int b = 0; b < param->write.len && b < 4; b++) {
                                v |= ((int)param->write.value[b]) << (8 * b);
                            }
                            esp_log_buffer_hex(TAG, param->write.value, param->write.len);
                            ESP_LOGI(TAG, "Set %s to %d", p->name, v);
                            val = cJSON_CreateNumber(v);
                            if (!val) {
                                status = ESP_GATT_NO_RESOURCES;
                            }
                        } else if (p->value_type == PROPERTY_TYPE_FLOAT) {
                            if (param->write.len < 4) {
                                status = ESP_GATT_INVALID_ATTR_LEN;
                            } else {
                                int mantissa = (int)(param->write.value[0] | (param->write.value[1] << 8) | (param->write.value[2] << 16));
                                if (mantissa & 0x800000) mantissa |= ~0xFFFFFF;
                                int exponent = (param->write.value[3] >= 128) ? (param->write.value[3] - 256) : param->write.value[3];
                                float f = (float)mantissa;
                                while (exponent > 0) { f *= 10.0f; exponent--; }
                                while (exponent < 0) { f /= 10.0f; exponent++; }
                                esp_log_buffer_hex(TAG, param->write.value, 4);
                                ESP_LOGI(TAG, "Set %s to %f", p->name, f);
                                val = cJSON_CreateNumber(f);
                                if (!val) {
                                    status = ESP_GATT_NO_RESOURCES;
                                }
                            }
                        } else {
                            uint16_t l = param->write.len;
                            if (l >= PROPERTY_VALUE_MAX) l = PROPERTY_VALUE_MAX - 1;
                            char string_value[PROPERTY_VALUE_MAX];
                            memcpy(string_value, param->write.value, l);
                            string_value[l] = 0;
                            val = cJSON_CreateString(string_value);
                            if (!val) {
                                status = ESP_GATT_NO_RESOURCES;
                            }
                        }

                        bool property_updated = false;
                        bool notify = false;
                        uint16_t prop_handle = 0;
                        esp_gatt_if_t prop_gatts_if = s_gatts_if;
                        uint8_t value_copy[PROPERTY_VALUE_MAX];
                        uint16_t len_copy = 0;

                        if (status == ESP_GATT_OK && val != NULL) {
                            _lock_acquire(&s_state_lock);
                            s_writing_prop_index = i;
                            s_writing_prop_task = xTaskGetCurrentTaskHandle();
                            _lock_release(&s_state_lock);

                            esp_err_t set_err = set_property(p->name, val, 0);

                            _lock_acquire(&s_state_lock);
                            s_writing_prop_index = -1;
                            s_writing_prop_task = NULL;
                            if (set_err == ESP_OK && s_service_running && handle_table &&
                                prop_value_index && prop_value_index[i] >= 0 && prop_value_buf && prop_value_len) {
                                serialize_property_locked(i);
                                prop_handle = handle_table[prop_value_index[i]];
                                prop_gatts_if = s_gatts_if;
                                len_copy = prop_value_len[i];
                                if (len_copy > 0) {
                                    memcpy(value_copy, prop_value_buf[i], len_copy);
                                }
                                notify = prop_notify_enabled[i] && s_connected &&
                                         s_conn_id == param->write.conn_id;
                                property_updated = true;
                            }
                            _lock_release(&s_state_lock);

                            if (set_err != ESP_OK) {
                                if (device_is_ota_output_locked() || ble_ota_is_active()) {
                                    status = ESP_GATT_BUSY;
                                } else if (set_err == ESP_ERR_INVALID_ARG) {
                                    status = ESP_GATT_INVALID_PDU;
                                } else {
                                    status = ESP_GATT_BUSY;
                                }
                            }
                        }
                        cJSON_Delete(val);

                        if (param->write.need_rsp) {
                            esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                        param->write.trans_id, status, NULL);
                        }
                        if (property_updated) {
                            esp_ble_gatts_set_attr_value(prop_handle, len_copy, value_copy);
                            if (notify) {
                                esp_ble_gatts_send_indicate(prop_gatts_if, param->write.conn_id,
                                                            prop_handle, len_copy, value_copy, false);
                            }
                        }
                        if (status != ESP_GATT_OK) {
                            break;
                        }
                        break;
                    }
                }
                if (!matched_prop && param->write.need_rsp) {
                    esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                param->write.trans_id, ESP_GATT_INVALID_HANDLE, NULL);
                    break;
                }
            }
            if (!device_is_ota_output_locked() && !ble_ota_is_active()) {
                update_last_msg_time();
            }
            break;
        }
        default:
            // ESP_LOGI(TAG, "default, event = %d", event);
            break;
    }
}

void device_ble_service_init(void) {
    size_t identity_len = 0;
    ESP_ERROR_CHECK(device_identity_write_json(
        (char *)s_identity_value, sizeof(s_identity_value), &identity_len));
    ESP_ERROR_CHECK(esp_ble_gatt_set_local_mtu(517));
    _lock_acquire(&s_state_lock);
    s_identity_value_len = (uint16_t)identity_len;
    s_ble_service_started = true;
    s_message_value_len = 0;
    reset_connection_locked();
    _lock_release(&s_state_lock);
    ESP_ERROR_CHECK(esp_ble_gatts_register_callback(gatts_profile_event_handler));
    ESP_ERROR_CHECK(esp_ble_gatts_app_register(APP_ID));
}

void device_ble_service_deinit(void) {
    _lock_acquire(&s_state_lock);
    if (!s_ble_service_started) {
        _lock_release(&s_state_lock);
        return;
    }
    s_ble_service_started = false;
    s_service_running = false;
    reset_connection_locked();
    free_gatt_table_locked();
    s_gatts_if = ESP_GATT_IF_NONE;
    s_message_value_len = 0;
    s_identity_value_len = 0;
    esp_timer_handle_t timer = boot_health_timer;
    boot_health_timer = NULL;
    _lock_release(&s_state_lock);
    ble_ota_on_disconnect(0);
    if (timer) {
        esp_timer_stop(timer);
        esp_err_t err = esp_timer_delete(timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Delete boot health timer failed: %s", esp_err_to_name(err));
        }
    }
}

void device_ble_send_message(const char *message) {
    if (!message) {
        return;
    }

    size_t len = strnlen(message, BLE_MESSAGE_MAX_LEN);
    if (len >= BLE_MESSAGE_MAX_LEN) {
        ESP_LOGW(TAG, "ble message truncated: %u >= %d", (unsigned)len, BLE_MESSAGE_MAX_LEN);
        len = BLE_MESSAGE_MAX_LEN - 1;
    }
    _lock_acquire(&s_state_lock);
    memcpy(s_message_value, message, len);
    s_message_value[len] = 0;
    s_message_value_len = (uint16_t)len;

    if (!s_service_running || !handle_table) {
        _lock_release(&s_state_lock);
        return;
    }

    uint16_t handle = handle_table[IDX_MESSAGE_VAL];
    esp_gatt_if_t gatts_if = s_gatts_if;
    int conn_id = conn_id_last;
    bool notify = s_message_notify_enabled && conn_id >= 0;
    _lock_release(&s_state_lock);

    // Bluedroid copies the payload when posting to BTC. Never hold the state
    // lock across a blocking post from an application task.
    esp_ble_gatts_set_attr_value(handle, len, (const uint8_t *)message);
    if (notify) {
        esp_ble_gatts_send_indicate(gatts_if, conn_id, handle, len, (uint8_t *)message, false);
    }
}

void device_ble_update_property(int i){
    _lock_acquire(&s_state_lock);
    if (!s_service_running || !handle_table || i < 0 || i >= device_properties_num ||
        prop_value_index[i] < 0) {
        _lock_release(&s_state_lock);
        return;
    }
    if (s_writing_prop_index == i && s_writing_prop_task == xTaskGetCurrentTaskHandle()) {
        _lock_release(&s_state_lock);
        return;
    }
    serialize_property_locked(i);
    uint16_t handle = handle_table[prop_value_index[i]];
    esp_gatt_if_t gatts_if = s_gatts_if;
    int conn_id = conn_id_last;
    bool notify = prop_notify_enabled[i] && conn_id >= 0;
    uint8_t value[PROPERTY_VALUE_MAX];
    uint16_t len = prop_value_len[i];
    memcpy(value, prop_value_buf[i], len);
    _lock_release(&s_state_lock);
    esp_ble_gatts_set_attr_value(handle, len, value);
    if (notify) {
        esp_ble_gatts_send_indicate(gatts_if, conn_id, handle, len, value, false);
    }
}

esp_err_t device_ble_ota_send_notify(uint32_t conn_gen, const uint8_t *data, uint16_t len)
{
    if (!data || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    _lock_acquire(&s_state_lock);
    if (!s_service_running || !s_connected || !handle_table || !s_ota_ctrl_notify_enabled ||
        conn_gen == 0 || s_conn_gen != conn_gen) {
        _lock_release(&s_state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    esp_gatt_if_t gatts_if = s_gatts_if;
    int conn_id = s_conn_id;
    uint16_t handle = handle_table[IDX_OTA_CTRL_VAL];
    _lock_release(&s_state_lock);
    return esp_ble_gatts_send_indicate(gatts_if, conn_id, handle, len, (uint8_t *)data, false);
}

void device_ble_ota_get_link_info(ble_ota_link_info_t *out)
{
    if (!out) {
        return;
    }
    _lock_acquire(&s_state_lock);
    *out = (ble_ota_link_info_t){
        .connected = s_service_running && s_connected,
        .conn_gen = s_service_running && s_connected ? s_conn_gen : 0,
        .has_bda = s_has_remote_bda,
        .mtu = s_mtu,
        .tx_phy = s_tx_phy,
        .rx_phy = s_rx_phy,
        .conn_interval = s_conn_interval,
        .dle_tx_len = s_dle_tx_len,
    };
    memcpy(out->remote_bda, s_remote_bda, sizeof(out->remote_bda));
    _lock_release(&s_state_lock);
}

