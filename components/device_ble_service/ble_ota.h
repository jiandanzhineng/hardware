#ifndef BLE_OTA_H
#define BLE_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_bt_defs.h"
#include "esp_err.h"
#include "esp_gatt_defs.h"

#define BLE_OTA_CTRL_MAX_LEN 64
#define BLE_OTA_DATA_MAX_LEN 512

typedef struct {
    bool connected;
    uint32_t conn_gen;
    bool has_bda;
    esp_bd_addr_t remote_bda;
    uint16_t mtu;
    uint8_t tx_phy;
    uint8_t rx_phy;
    uint16_t conn_interval;
    uint16_t dle_tx_len;
} ble_ota_link_info_t;

// Internal transport hooks provided by device_ble_service.c
esp_err_t device_ble_ota_send_notify(uint32_t conn_gen, const uint8_t *data, uint16_t len);
void device_ble_ota_get_link_info(ble_ota_link_info_t *out);

// Handlers called from device_ble_service.c GATT callbacks
bool ble_ota_is_active(void);
esp_gatt_status_t ble_ota_validate_ctrl_write(const uint8_t *data, uint16_t len);
void ble_ota_on_ctrl_write(const uint8_t *data, uint16_t len, uint32_t conn_gen);
void ble_ota_on_data_write(const uint8_t *data, uint16_t len, uint32_t conn_gen);
void ble_ota_on_disconnect(uint32_t conn_gen);
void ble_ota_request_emergency_abort(void);

#endif // BLE_OTA_H
