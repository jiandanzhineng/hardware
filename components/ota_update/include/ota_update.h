#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_err.h"
#include "esp_partition.h"

#ifdef __cplusplus
extern "C" {
#endif

#define US_FW_SKU_DESC_MAGIC   0x55534B55UL /* uint32 LE bytes: 55 4B 53 55 ("UKSU") */
#define US_FW_SKU_DESC_VERSION 1U
#define US_FW_SKU_DESC_OFFSET \
    (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t device_type_index;
    char device_type_name[24];
    uint32_t reserved[8];
} us_firmware_sku_desc_t;

_Static_assert(sizeof(us_firmware_sku_desc_t) == 64, "us_firmware_sku_desc_t must be 64 bytes");
_Static_assert(US_FW_SKU_DESC_OFFSET == 0x120, "Unexpected SKU descriptor offset in app image");

/**
 * @brief Return the compiled-in SKU descriptor embedded in .rodata_custom_desc.
 */
const us_firmware_sku_desc_t *ota_get_running_sku_desc(void);

/**
 * @brief Verify that the staged app image in partition matches this firmware's project and SKU.
 *
 * Returns ESP_OK when valid and matching, ESP_ERR_NOT_FOUND when the SKU descriptor is missing
 * or malformed, ESP_ERR_INVALID_VERSION when project_name or SKU mismatches, or
 * ESP_ERR_OTA_VALIDATE_FAILED / ESP_ERR_INVALID_ARG on read/descriptor errors.
 */
esp_err_t ota_verify_partition_sku(const esp_partition_t *partition,
                                   char *found_sku_out,
                                   size_t found_sku_len);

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
/** Request immediate abort of any active Wi-Fi or BLE OTA for physical safety. */
void ota_request_emergency_abort(void);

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
