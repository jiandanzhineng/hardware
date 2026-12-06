#ifndef DEVICE_BLE_SERVICE_H
#define DEVICE_BLE_SERVICE_H

#include <stdbool.h>
#include "esp_gap_ble_api.h"

void device_ble_service_init(void);
void device_ble_service_deinit(void);
void device_ble_service_handle_gap_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);
// Wi-Fi operations initiated by BLE must not overlap OTA's Wi-Fi teardown.
bool device_ble_try_lock_wifi(void);
void device_ble_unlock_wifi(void);
void device_ble_update_property(int index);
void device_ble_send_message(const char *message);

#endif
