#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <inttypes.h>
#include <sys/lock.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_app_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include "base_device.h"
#include "ota_update.h"
#include "smqtt.h" // For reporting status

// Extern from smqtt
extern esp_mqtt_client_handle_t smqtt_client;
extern char publish_topic[32];

__attribute__((weak)) void ble_ota_request_emergency_abort(void) {}

static const char *TAG = "OTA_UPDATE";
static portMUX_TYPE s_ota_state_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_ota_in_progress = false;
static bool s_wifi_ota_abort_requested = false;
static int s_ota_progress = 0;
static _lock_t s_app_confirm_lock;

_Static_assert(sizeof(DEVICE_TYPE_NAME) <= sizeof(((us_firmware_sku_desc_t *)0)->device_type_name),
               "DEVICE_TYPE_NAME exceeds us_firmware_sku_desc_t::device_type_name");

// Embedded immediately after esp_app_desc (.rodata_desc) at fixed image offset 0x120.
const __attribute__((section(".rodata_custom_desc"), used, aligned(4)))
us_firmware_sku_desc_t us_firmware_sku_desc = {
    .magic = US_FW_SKU_DESC_MAGIC,
    .version = US_FW_SKU_DESC_VERSION,
    .device_type_index = DEVICE_TYPE_INDEX,
    .device_type_name = DEVICE_TYPE_NAME,
    .reserved = {0},
};

const us_firmware_sku_desc_t *ota_get_running_sku_desc(void) {
    return &us_firmware_sku_desc;
}

esp_err_t ota_verify_partition_sku(const esp_partition_t *partition,
                                   char *found_sku_out,
                                   size_t found_sku_len) {
    if (found_sku_out && found_sku_len > 0) {
        found_sku_out[0] = '\0';
    }
    if (!partition) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_app_desc_t app_desc = {0};
    esp_err_t err = esp_ota_get_partition_description(partition, &app_desc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read OTA app_desc: %s", esp_err_to_name(err));
        return ESP_ERR_OTA_VALIDATE_FAILED;
    }
    if (strncmp(app_desc.project_name, "under_silicon", sizeof(app_desc.project_name)) != 0) {
        ESP_LOGE(TAG, "Unexpected OTA project_name: %.*s",
                 (int)sizeof(app_desc.project_name), app_desc.project_name);
        if (found_sku_out && found_sku_len > 0) {
            snprintf(found_sku_out, found_sku_len, "project:%.*s",
                     (int)sizeof(app_desc.project_name), app_desc.project_name);
        }
        return ESP_ERR_INVALID_VERSION;
    }

    us_firmware_sku_desc_t sku_desc = {0};
    err = esp_partition_read(partition, US_FW_SKU_DESC_OFFSET, &sku_desc, sizeof(sku_desc));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read OTA SKU descriptor at 0x%x: %s",
                 (unsigned)US_FW_SKU_DESC_OFFSET, esp_err_to_name(err));
        return ESP_ERR_OTA_VALIDATE_FAILED;
    }
    if (sku_desc.magic != US_FW_SKU_DESC_MAGIC || sku_desc.version != US_FW_SKU_DESC_VERSION) {
        ESP_LOGE(TAG, "Missing or unsupported OTA SKU descriptor: magic=0x%08" PRIx32 " ver=%u (expected %s)",
                 sku_desc.magic, (unsigned)sku_desc.version, us_firmware_sku_desc.device_type_name);
        if (found_sku_out && found_sku_len > 0) {
            strlcpy(found_sku_out, "<missing>", found_sku_len);
        }
        return ESP_ERR_NOT_FOUND;
    }
    if (sku_desc.device_type_name[sizeof(sku_desc.device_type_name) - 1] != '\0' ||
        sku_desc.device_type_name[0] == '\0') {
        ESP_LOGE(TAG, "Malformed OTA SKU device_type_name (expected %s)",
                 us_firmware_sku_desc.device_type_name);
        if (found_sku_out && found_sku_len > 0) {
            strlcpy(found_sku_out, "<invalid>", found_sku_len);
        }
        return ESP_ERR_NOT_FOUND;
    }

    if (found_sku_out && found_sku_len > 0) {
        strlcpy(found_sku_out, sku_desc.device_type_name, found_sku_len);
    }

    if (sku_desc.device_type_index != us_firmware_sku_desc.device_type_index ||
        strcmp(sku_desc.device_type_name, us_firmware_sku_desc.device_type_name) != 0) {
        ESP_LOGE(TAG, "OTA SKU mismatch: expected %s (idx=%u), found %s (idx=%u)",
                 us_firmware_sku_desc.device_type_name, (unsigned)us_firmware_sku_desc.device_type_index,
                 sku_desc.device_type_name, (unsigned)sku_desc.device_type_index);
        return ESP_ERR_INVALID_VERSION;
    }

    ESP_LOGI(TAG, "Verified OTA image SKU: %s (idx=%u, ver=%.*s)",
             sku_desc.device_type_name, (unsigned)sku_desc.device_type_index,
             (int)sizeof(app_desc.version), app_desc.version);
    return ESP_OK;
}

bool ota_try_begin(void) {
    bool can_begin = false;

    portENTER_CRITICAL(&s_ota_state_mux);
    if (!s_ota_in_progress) {
        s_ota_in_progress = true;
        s_wifi_ota_abort_requested = false;
        s_ota_progress = 0;
        can_begin = true;
    }
    portEXIT_CRITICAL(&s_ota_state_mux);

#ifdef CONFIG_DEVICE_SK02
    // Reserve OTA first, then check the release state without holding a spinlock.
    if (can_begin && sk02_release_busy()) {
        portENTER_CRITICAL(&s_ota_state_mux);
        s_ota_in_progress = false;
        portEXIT_CRITICAL(&s_ota_state_mux);
        ESP_LOGW(TAG, "OTA deferred: SK02 release protection active");
        return false;
    }
#endif
    return can_begin;
}

static bool ota_is_wifi_abort_requested(void) {
    portENTER_CRITICAL(&s_ota_state_mux);
    bool aborted = s_wifi_ota_abort_requested;
    portEXIT_CRITICAL(&s_ota_state_mux);
    return aborted;
}

void ota_request_emergency_abort(void) {
    portENTER_CRITICAL(&s_ota_state_mux);
    if (s_ota_in_progress) {
        s_wifi_ota_abort_requested = true;
    }
    portEXIT_CRITICAL(&s_ota_state_mux);
    ble_ota_request_emergency_abort();
}

static void wifi_ota_fail_cleanup(void) {
    // Re-stop outputs and release the output lock BEFORE releasing the global OTA lock
    // so a concurrent OTA cannot acquire the global lock and have its output lock cleared.
    device_safe_stop_outputs();
    device_set_ota_output_lock(false);
    ota_release_lock();
}

static void ota_set_progress(int progress) {
    if (progress < 0) progress = 0;
    if (progress > 100) progress = 100;

    portENTER_CRITICAL(&s_ota_state_mux);
    s_ota_progress = progress;
    portEXIT_CRITICAL(&s_ota_state_mux);
}

static int ota_get_progress(void) {
    int progress = 0;

    portENTER_CRITICAL(&s_ota_state_mux);
    progress = s_ota_progress;
    portEXIT_CRITICAL(&s_ota_state_mux);

    return progress;
}

void ota_release_lock(void) {
    portENTER_CRITICAL(&s_ota_state_mux);
    s_ota_in_progress = false;
    s_ota_progress = 0;
    portEXIT_CRITICAL(&s_ota_state_mux);
}

bool ota_is_in_progress(void) {
    portENTER_CRITICAL(&s_ota_state_mux);
    bool in_progress = s_ota_in_progress;
    portEXIT_CRITICAL(&s_ota_state_mux);
    return in_progress;
}

// Report status through every active business-message transport.
static void report_ota_status(const char *status, int progress, const char *msg) {
    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddStringToObject(root, "method", "ota_status");
        cJSON_AddStringToObject(root, "status", status);
        cJSON_AddNumberToObject(root, "progress", progress);
        if (msg) cJSON_AddStringToObject(root, "msg", msg);
        
        device_publish_message(root);
    }
}

static esp_err_t _http_event_handler(esp_http_client_event_t *evt) {
    switch (evt->event_id) {
        case HTTP_EVENT_ERROR:
            ESP_LOGD(TAG, "HTTP_EVENT_ERROR");
            break;
        case HTTP_EVENT_ON_CONNECTED:
            ESP_LOGD(TAG, "HTTP_EVENT_ON_CONNECTED");
            break;
        case HTTP_EVENT_HEADER_SENT:
            ESP_LOGD(TAG, "HTTP_EVENT_HEADER_SENT");
            break;
        case HTTP_EVENT_ON_HEADER:
            ESP_LOGD(TAG, "HTTP_EVENT_ON_HEADER, key=%s, value=%s", evt->header_key, evt->header_value);
            break;
        case HTTP_EVENT_ON_DATA:
            ESP_LOGD(TAG, "HTTP_EVENT_ON_DATA, len=%d", evt->data_len);
            break;
        case HTTP_EVENT_ON_FINISH:
            ESP_LOGD(TAG, "HTTP_EVENT_ON_FINISH");
            break;
        case HTTP_EVENT_DISCONNECTED:
            ESP_LOGD(TAG, "HTTP_EVENT_DISCONNECTED");
            break;
        case HTTP_EVENT_REDIRECT:
            ESP_LOGD(TAG, "HTTP_EVENT_REDIRECT");
            break;
    }
    return ESP_OK;
}

static void ota_task_entry(void *pvParameter) {
    char *url = (char *)pvParameter;
    ESP_LOGI(TAG, "Starting OTA update task from %s", url);
    ota_set_progress(0);
    report_ota_status("start", 0, "Starting update");

    if (ota_is_wifi_abort_requested()) {
        ESP_LOGW(TAG, "Wi-Fi OTA aborted before start by emergency safety request");
        report_ota_status("failed", 0, "OTA aborted by emergency safety");
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }

    esp_http_client_config_t config = {
        .url = url,
        //.cert_pem = (char *)server_cert_pem_start, // Add certificate if HTTPS
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = _http_event_handler,
        .keep_alive_enable = true,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .skip_cert_common_name_check = false,
    };

    esp_https_ota_config_t ota_config = {
        .http_config = &config,
    };

    esp_https_ota_handle_t https_ota_handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_config, &https_ota_handle);
    if (err != ESP_OK) {
        char msg[64];
        snprintf(msg, sizeof(msg), "OTA begin failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "ESP HTTPS OTA Begin failed: %s (0x%x)", esp_err_to_name(err), err);
        report_ota_status("failed", 0, msg);
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }

    esp_app_desc_t app_desc;
    err = esp_https_ota_get_img_desc(https_ota_handle, &app_desc);
    if (err != ESP_OK) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Get image desc failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "esp_https_ota_get_img_desc failed: %s", esp_err_to_name(err));
        esp_https_ota_abort(https_ota_handle);
        report_ota_status("failed", 0, msg);
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }
    if (strncmp(app_desc.project_name, "under_silicon", sizeof(app_desc.project_name)) != 0) {
        char msg[80];
        snprintf(msg, sizeof(msg), "Unexpected firmware project: %.*s",
                 (int)sizeof(app_desc.project_name), app_desc.project_name);
        ESP_LOGE(TAG, "%s", msg);
        esp_https_ota_abort(https_ota_handle);
        report_ota_status("failed", 0, msg);
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "New firmware version: %.*s", (int)sizeof(app_desc.version), app_desc.version);

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (update_part == NULL) {
        ESP_LOGE(TAG, "No passive OTA update partition found");
        esp_https_ota_abort(https_ota_handle);
        report_ota_status("failed", 0, "No OTA update partition");
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }

    int last_progress = -1;
    int last_progress_value = 0;
    bool sku_checked = false;
    while (1) {
        if (ota_is_wifi_abort_requested()) {
            ESP_LOGW(TAG, "Wi-Fi OTA aborted mid-download by emergency safety request");
            esp_https_ota_abort(https_ota_handle);
            report_ota_status("failed", last_progress_value, "OTA aborted by emergency safety");
            wifi_ota_fail_cleanup();
            free(url);
            vTaskDelete(NULL);
            return;
        }
        err = esp_https_ota_perform(https_ota_handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        int read_len = esp_https_ota_get_image_len_read(https_ota_handle);
        int total_len = esp_https_ota_get_image_size(https_ota_handle);
        int progress = (total_len > 0) ? (read_len * 100 / total_len) : 0;
        last_progress_value = progress;
        ota_set_progress(progress);

        if (!sku_checked &&
            read_len >= (int)(US_FW_SKU_DESC_OFFSET + sizeof(us_firmware_sku_desc_t) + 16)) {
            char found_sku[32] = {0};
            esp_err_t sku_err = ota_verify_partition_sku(update_part, found_sku, sizeof(found_sku));
            if (sku_err != ESP_OK) {
                char msg[96];
                if (sku_err == ESP_ERR_NOT_FOUND) {
                    snprintf(msg, sizeof(msg), "Missing firmware SKU descriptor (expected %s)",
                             DEVICE_TYPE_NAME);
                } else {
                    snprintf(msg, sizeof(msg), "Firmware SKU mismatch: expected %s, found %s",
                             DEVICE_TYPE_NAME, found_sku[0] ? found_sku : "unknown");
                }
                ESP_LOGE(TAG, "%s", msg);
                esp_https_ota_abort(https_ota_handle);
                report_ota_status("failed", last_progress_value, msg);
                wifi_ota_fail_cleanup();
                free(url);
                vTaskDelete(NULL);
                return;
            }
            sku_checked = true;
        }
        
        if (progress != last_progress && progress % 10 == 0) {
            ESP_LOGI(TAG, "OTA Progress: %d%%", progress);
            report_ota_status("downloading", progress, NULL);
            last_progress = progress;
        }
    }

    int read_len = esp_https_ota_get_image_len_read(https_ota_handle);
    int total_len = esp_https_ota_get_image_size(https_ota_handle);
    if (total_len > 0) {
        last_progress_value = read_len * 100 / total_len;
    }
    ota_set_progress(last_progress_value);

    if (err != ESP_OK) {
        char msg[80];
        snprintf(msg, sizeof(msg), "OTA perform failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "OTA perform failed: %s (0x%x), read=%d/%d, progress=%d%%",
                 esp_err_to_name(err), err, read_len, total_len, last_progress_value);
        esp_https_ota_abort(https_ota_handle);
        report_ota_status("failed", last_progress_value, msg);
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }

    if (ota_is_wifi_abort_requested()) {
        ESP_LOGW(TAG, "Wi-Fi OTA aborted before commit by emergency safety request");
        esp_https_ota_abort(https_ota_handle);
        report_ota_status("failed", last_progress_value, "OTA aborted by emergency safety");
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }

    // Mandatory pre-commit SKU check before esp_https_ota_finish() calls esp_ota_set_boot_partition().
    {
        char found_sku[32] = {0};
        esp_err_t sku_err = ota_verify_partition_sku(update_part, found_sku, sizeof(found_sku));
        if (sku_err != ESP_OK) {
            char msg[96];
            if (sku_err == ESP_ERR_NOT_FOUND) {
                snprintf(msg, sizeof(msg), "Missing firmware SKU descriptor (expected %s)",
                         DEVICE_TYPE_NAME);
            } else {
                snprintf(msg, sizeof(msg), "Firmware SKU mismatch: expected %s, found %s",
                         DEVICE_TYPE_NAME, found_sku[0] ? found_sku : "unknown");
            }
            ESP_LOGE(TAG, "%s", msg);
            esp_https_ota_abort(https_ota_handle);
            report_ota_status("failed", last_progress_value, msg);
            wifi_ota_fail_cleanup();
            free(url);
            vTaskDelete(NULL);
            return;
        }
    }

    // Re-check emergency abort right before esp_https_ota_finish() commits the new boot partition.
    if (ota_is_wifi_abort_requested()) {
        ESP_LOGW(TAG, "Wi-Fi OTA aborted immediately before commit by emergency safety request");
        esp_https_ota_abort(https_ota_handle);
        report_ota_status("failed", last_progress_value, "OTA aborted by emergency safety");
        wifi_ota_fail_cleanup();
        free(url);
        vTaskDelete(NULL);
        return;
    }

    esp_err_t finish_err = esp_https_ota_finish(https_ota_handle);
    if (finish_err == ESP_OK) {
        if (ota_is_wifi_abort_requested()) {
            ESP_LOGW(TAG, "Wi-Fi OTA aborted after finish by emergency safety request; reverting boot partition");
            const esp_partition_t *running = esp_ota_get_running_partition();
            if (running) {
                esp_err_t revert_err = esp_ota_set_boot_partition(running);
                if (revert_err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to revert boot partition: %s", esp_err_to_name(revert_err));
                }
            }
            report_ota_status("failed", last_progress_value, "OTA aborted by emergency safety");
            wifi_ota_fail_cleanup();
            free(url);
            vTaskDelete(NULL);
            return;
        }
        ESP_LOGI(TAG, "OTA upgrade successful. Rebooting...");
        ota_set_progress(100);
        report_ota_status("success", 100, "Rebooting");
        // Keep device_is_ota_output_locked() active through reboot unless emergency abort arrives.
        for (int i = 0; i < 10; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            if (ota_is_wifi_abort_requested()) {
                ESP_LOGW(TAG, "Wi-Fi OTA reboot cancelled by emergency safety request; reverting boot partition");
                const esp_partition_t *running = esp_ota_get_running_partition();
                if (running) {
                    esp_err_t revert_err = esp_ota_set_boot_partition(running);
                    if (revert_err != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to revert boot partition: %s", esp_err_to_name(revert_err));
                    }
                }
                wifi_ota_fail_cleanup();
                free(url);
                vTaskDelete(NULL);
                return;
            }
        }
        esp_restart();
    } else {
        char msg[80];
        snprintf(msg, sizeof(msg), "OTA finish failed: %s", esp_err_to_name(finish_err));
        ESP_LOGE(TAG, "OTA finish failed: %s (0x%x), read=%d/%d, progress=%d%%",
                 esp_err_to_name(finish_err), finish_err, read_len, total_len, last_progress_value);
        report_ota_status("failed", last_progress_value, msg);
        wifi_ota_fail_cleanup();
    }
    
    free(url);
    vTaskDelete(NULL);
}

void ota_perform_update(const char *url) {
    if (url == NULL || url[0] == '\0') {
        ESP_LOGE(TAG, "OTA update command missing URL");
        report_ota_status("failed", 0, "Missing URL");
        return;
    }

    if (!ota_try_begin()) {
        ESP_LOGW(TAG, "OTA update ignored: already in progress");
        report_ota_status("busy", ota_get_progress(), "OTA already in progress");
        return;
    }

    device_set_ota_output_lock(true);
    device_safe_stop_outputs();

    char *url_copy = strdup(url);
    if (url_copy) {
        BaseType_t ret = xTaskCreate(ota_task_entry, "ota_task", 8192, url_copy, 5, NULL);
        if (ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create OTA task");
            report_ota_status("failed", 0, "Failed to create OTA task");
            free(url_copy);
            wifi_ota_fail_cleanup();
        }
    } else {
        ESP_LOGE(TAG, "Failed to allocate memory for URL");
        report_ota_status("failed", 0, "Failed to allocate URL");
        wifi_ota_fail_cleanup();
    }
}

esp_err_t ota_mark_app_valid(void) {
    // First-ready and the BLE boot timer can confirm the same image.
    _lock_acquire(&s_app_confirm_lock);
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    esp_err_t err = esp_ota_get_state_partition(running, &ota_state);
    if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_NOT_SUPPORTED) {
        err = ESP_OK; // No OTA state to confirm (e.g. a factory image).
    } else if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get running partition state: %s", esp_err_to_name(err));
    } else if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        err = esp_ota_mark_app_valid_cancel_rollback();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to mark app as valid: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "App marked as valid, rollback cancelled.");
        }
    }
    _lock_release(&s_app_confirm_lock);
    return err;
}
