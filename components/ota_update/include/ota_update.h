#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Manually trigger an OTA update from a specific URL
 * 
 * This function spawns a task to download and install the firmware from the given URL.
 * 
 * @param url The URL of the firmware (.bin) or version file (.json) - Implementation decides.
 *            Based on user request "device gets upgrade file according to url link", 
 *            we treat this as the firmware URL.
 */
void ota_perform_update(const char *url);

/** Shared Wi-Fi/BLE OTA lock. Only the successful acquirer may release it. */
bool ota_try_begin(void);
void ota_release_lock(void);
bool ota_is_in_progress(void);

/**
 * @brief Mark the current running app as valid to cancel rollback
 * 
 * This should be called after the device has successfully booted and verified its functionality
 * (e.g. connected to Wi-Fi/MQTT).
 */
esp_err_t ota_mark_app_valid(void);

#ifdef __cplusplus
}
#endif
