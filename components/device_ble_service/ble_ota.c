#include "ble_ota.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/lock.h>

#include "device_ble_service.h"
#include "base_device.h"
#include "device_common.h"
#include "esp_gap_ble_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "miniz.h"
#include "ota_update.h"
#include "smqtt.h"

#define TAG "BLE_OTA"

// Commands on 0xFF05 (Host -> Device)
#define CMD_START       0x01
#define CMD_FINISH      0x02
#define CMD_SYNC        0x03
#define CMD_ABORT       0x04
#define CMD_LINK_INFO   0x05

#define CMD_START_LEN   44

// CMD_START flags
#define OTA_FLAG_COMPRESSED 0x01
#define OTA_FLAG_SEQUENTIAL 0x02
#define OTA_FLAG_FAST_LINK  0x04

// Events on 0xFF05 (Device -> Host)
#define EVT_READY       0x81
#define EVT_ACK         0x82
#define EVT_DONE        0x83
#define EVT_LINK        0x84

// Status codes
#define STATUS_OK              0x00
#define STATUS_SYNC_RECOVERY   0x01
#define STATUS_NO_MEM          0x02
#define STATUS_OTA_BEGIN_ERR   0x03
#define STATUS_BAD_PARAM       0x04
#define STATUS_BUSY            0x05
#define STATUS_SHA256_MISMATCH 0x10
#define STATUS_SIZE_MISMATCH   0x11
#define STATUS_INFLATE_ERR     0x12
#define STATUS_OTA_END_ERR     0x13
#define STATUS_SET_BOOT_ERR    0x14
#define STATUS_FLASH_WRITE_ERR 0x15
#define STATUS_DEVICE_MISMATCH 0x16
#define STATUS_ABORTED         0xFE

#define OTA_WIN_MIN         1024U
#define OTA_WIN_MAX         16384U
#define OTA_TASK_STACK_SIZE 6144U
#define OTA_TASK_PRIO       5
#define OTA_INACTIVITY_TIMEOUT_US (60LL * 1000000LL)
#define OTA_TOTAL_TIMEOUT_US (15LL * 60LL * 1000000LL)

typedef enum {
    OTA_STATE_IDLE = 0,
    OTA_STATE_STARTING,
    OTA_STATE_RECEIVING,
    OTA_STATE_FLUSHING,
    OTA_STATE_FINISHING,
    OTA_STATE_ABORTING,
    OTA_STATE_REBOOTING,
} ota_state_t;

typedef struct {
    uint8_t flags;
    uint16_t window_size;
    uint32_t raw_size;
    uint32_t wire_size;
    uint8_t expected_sha256[32];
} ota_start_req_t;

static _lock_t s_ota_lock;
static _lock_t s_wifi_lock;
static TaskHandle_t s_ota_task = NULL;

// The OTA worker owns the active image, SHA context and dictionary. GATT
// callbacks only buffer packets in RECEIVING and queue operations for it.
static ota_state_t s_state = OTA_STATE_IDLE;
static ota_start_req_t s_start_req;
static bool s_abort_requested = false;
static bool s_emergency_abort_requested = false;
static bool s_abort_send_ack = false;
static bool s_sync_queued = false;
static bool s_finish_queued = false;
static uint32_t s_session_conn_gen = 0;
static int64_t s_session_start_us = 0;
static int64_t s_last_activity_us = 0;

static uint8_t *s_out_dict = NULL;
static uint8_t *s_win_buf = NULL;
static tinfl_decompressor *s_inflator = NULL;

static uint16_t s_window_size = 0;
static uint16_t s_win_len = 0;
static uint16_t s_flush_len = 0;
static bool s_flush_is_sync = false;
static uint32_t s_raw_size = 0;
static uint32_t s_wire_size = 0;
static uint32_t s_wire_processed = 0;
static uint32_t s_expected_offset = 0;
static uint32_t s_raw_written = 0;
static uint16_t s_drop_cnt = 0;
static bool s_waiting_for_sync;

// Worker-only state (only accessed by ble_ota_task during an active session)
static bool s_compressed = false;
static uint8_t s_expected_sha256[32];
static size_t s_dict_ofs = 0;
static bool s_inflate_done = false;
static const esp_partition_t *s_update_part = NULL;
static esp_ota_handle_t s_ota_handle = 0;
static bool s_ota_active = false;
static bool s_global_ota_locked = false;
static bool s_output_locked = false;
static mbedtls_sha256_context s_sha_ctx;
static bool s_sha_active = false;
static int64_t s_start_time_us = 0;
static uint64_t s_flash_write_us = 0;
static uint32_t s_min_free_heap = UINT32_MAX;
static bool s_wifi_owned;
static bool s_wifi_stopped;
static bool s_wifi_deinited;
static bool s_wifi_restart_on_failure;
static wifi_mode_t s_saved_wifi_mode;
static wifi_config_t s_saved_sta_cfg;
static bool s_has_saved_sta_cfg = false;

bool device_ble_try_lock_wifi(void)
{
    return _lock_try_acquire(&s_wifi_lock) == 0;
}

void device_ble_unlock_wifi(void)
{
    _lock_release(&s_wifi_lock);
}

static inline uint16_t get_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t get_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void put_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static inline void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void sample_min_free_heap(void)
{
    uint32_t cur = (uint32_t)esp_get_free_heap_size();
    if (cur < s_min_free_heap) {
        s_min_free_heap = cur;
    }
}

static esp_err_t send_evt_ready(uint32_t conn_gen, uint8_t status, uint16_t mtu, uint16_t window_size,
                           uint8_t tx_phy, uint8_t rx_phy, uint16_t conn_interval,
                           uint32_t erase_ms, uint32_t free_heap)
{
    uint8_t pkt[20];
    pkt[0] = EVT_READY;
    pkt[1] = status;
    put_u16_le(pkt + 2, mtu);
    put_u16_le(pkt + 4, window_size);
    pkt[6] = tx_phy;
    pkt[7] = rx_phy;
    put_u16_le(pkt + 8, conn_interval);
    put_u32_le(pkt + 10, erase_ms);
    put_u32_le(pkt + 14, free_heap);
    put_u16_le(pkt + 18, 0);
    esp_err_t err = device_ble_ota_send_notify(conn_gen, pkt, sizeof(pkt));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "EVT_READY(0x%02x) notify failed: %s", status, esp_err_to_name(err));
    }
    return err;
}

static void send_evt_ack(uint32_t conn_gen, uint8_t status, uint32_t wire_offset, uint32_t raw_written,
                         uint16_t flush_ms, uint16_t drop_cnt, uint16_t conn_interval)
{
    uint8_t pkt[16];
    pkt[0] = EVT_ACK;
    pkt[1] = status;
    put_u32_le(pkt + 2, wire_offset);
    put_u32_le(pkt + 6, raw_written);
    put_u16_le(pkt + 10, flush_ms);
    put_u16_le(pkt + 12, drop_cnt);
    put_u16_le(pkt + 14, conn_interval);
    esp_err_t err = device_ble_ota_send_notify(conn_gen, pkt, sizeof(pkt));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "EVT_ACK(0x%02x) notify failed: %s", status, esp_err_to_name(err));
    }
}

static void send_evt_done(uint32_t conn_gen, uint8_t status, uint32_t total_device_ms, uint32_t flash_write_ms,
                          uint32_t min_free_heap, uint16_t drop_cnt,
                          uint8_t tx_phy, uint8_t rx_phy)
{
    uint8_t pkt[18];
    pkt[0] = EVT_DONE;
    pkt[1] = status;
    put_u32_le(pkt + 2, total_device_ms);
    put_u32_le(pkt + 6, flash_write_ms);
    put_u32_le(pkt + 10, min_free_heap);
    put_u16_le(pkt + 14, drop_cnt);
    pkt[16] = tx_phy;
    pkt[17] = rx_phy;
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt <= 3; ++attempt) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        err = device_ble_ota_send_notify(conn_gen, pkt, sizeof(pkt));
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            break;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "EVT_DONE(0x%02x) notify failed: %s", status, esp_err_to_name(err));
    }
}

static void send_evt_link(uint32_t conn_gen)
{
    ble_ota_link_info_t link;
    device_ble_ota_get_link_info(&link);
    if (link.conn_gen != conn_gen) {
        return;
    }
    uint8_t pkt[14];
    pkt[0] = EVT_LINK;
    pkt[1] = STATUS_OK;
    put_u16_le(pkt + 2, link.mtu);
    pkt[4] = link.tx_phy;
    pkt[5] = link.rx_phy;
    put_u16_le(pkt + 6, link.conn_interval);
    put_u16_le(pkt + 8, link.dle_tx_len);
    put_u32_le(pkt + 10, (uint32_t)esp_get_free_heap_size());
    esp_err_t err = device_ble_ota_send_notify(conn_gen, pkt, sizeof(pkt));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "EVT_LINK notify failed: %s", esp_err_to_name(err));
    }
}

static void cleanup_session_resources(void)
{
    if (s_ota_active) {
        esp_ota_abort(s_ota_handle);
        s_ota_active = false;
    }
    if (s_sha_active) {
        mbedtls_sha256_free(&s_sha_ctx);
        s_sha_active = false;
    }
    // Reception is disabled before cleanup. The worker is the sole owner here.
    free(s_inflator);
    free(s_win_buf);
    free(s_out_dict);
    s_inflator = NULL;
    s_win_buf = NULL;
    s_out_dict = NULL;
}

static void restore_wifi_after_failure(void)
{
    if (!s_wifi_owned) {
        return;
    }
    ble_ota_link_info_t link;
    device_ble_ota_get_link_info(&link);
    bool should_restart_wifi = !link.connected || s_wifi_restart_on_failure;
    esp_err_t err = ESP_OK;
    if (s_wifi_deinited) {
        // Startup already set up the network interfaces and event handlers.
        // Reinitialize only the driver. The network interfaces still exist.
        wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&config);
        if (err == ESP_OK) {
            wifi_mode_t mode = s_saved_wifi_mode == WIFI_MODE_APSTA ? WIFI_MODE_APSTA : WIFI_MODE_STA;
            err = esp_wifi_set_mode(mode);
        }
        if (err == ESP_OK && s_has_saved_sta_cfg) {
            err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
            if (err == ESP_OK) {
                err = esp_wifi_set_config(WIFI_IF_STA, &s_saved_sta_cfg);
            }
        }
    }
    if (err == ESP_OK && should_restart_wifi) {
        app_enter_wifi_mode();
        if (s_wifi_deinited || s_wifi_stopped) {
            err = esp_wifi_start();
        }
        if (err == ESP_OK && s_has_saved_sta_cfg) {
            esp_err_t conn_err = esp_wifi_connect();
            if (conn_err != ESP_OK && conn_err != ESP_ERR_WIFI_CONN && conn_err != ESP_ERR_WIFI_STATE) {
                ESP_LOGE(TAG, "Reconnect Wi-Fi after OTA: %s", esp_err_to_name(conn_err));
                err = conn_err;
            }
        }
        if (err == ESP_OK && !s_wifi_deinited && !s_wifi_stopped) {
            // Wi-Fi was never stopped (e.g., smqtt_stop_and_wait timed out and returned BUSY).
            // When STA remains associated, WIFI_EVENT_STA_CONNECTED will not re-fire, so
            // explicitly restart MQTT here.
            wifi_ap_record_t ap_info;
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                ESP_LOGI(TAG, "STA still associated after OTA failure; restarting MQTT");
                mqtt_app_start();
            }
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Restore Wi-Fi after OTA: %s", esp_err_to_name(err));
    }
    s_wifi_stopped = false;
    s_wifi_deinited = false;
    s_wifi_owned = false;
    s_wifi_restart_on_failure = false;
    s_has_saved_sta_cfg = false;
    memset(&s_saved_sta_cfg, 0, sizeof(s_saved_sta_cfg));
    device_ble_unlock_wifi();
}

static void release_global_ota_lock(void)
{
    if (s_global_ota_locked) {
        ota_release_lock();
        s_global_ota_locked = false;
    }
}

static void return_to_idle(void)
{
    if (s_output_locked) {
        device_safe_stop_outputs();
        device_set_ota_output_lock(false);
        s_output_locked = false;
    }
    release_global_ota_lock();
    _lock_acquire(&s_ota_lock);
    s_abort_requested = false;
    s_emergency_abort_requested = false;
    s_abort_send_ack = false;
    s_sync_queued = false;
    s_finish_queued = false;
    s_session_conn_gen = 0;
    s_session_start_us = 0;
    s_last_activity_us = 0;
    s_state = OTA_STATE_IDLE;
    _lock_release(&s_ota_lock);
}

static bool is_abort_requested(void)
{
    _lock_acquire(&s_ota_lock);
    bool aborted = s_abort_requested;
    _lock_release(&s_ota_lock);
    return aborted;
}

// Caller holds s_ota_lock. The total cap also applies if frequent SYNCs keep
// the worker busy enough that it never waits in RECEIVING.
static bool request_timeout_abort_locked(void)
{
    if (s_abort_requested || s_state == OTA_STATE_IDLE || s_state == OTA_STATE_REBOOTING) {
        return false;
    }
    int64_t now_us = esp_timer_get_time();
    if (now_us - s_session_start_us < OTA_TOTAL_TIMEOUT_US &&
        (s_state != OTA_STATE_RECEIVING || now_us - s_last_activity_us < OTA_INACTIVITY_TIMEOUT_US)) {
        return false;
    }
    s_abort_requested = true;
    s_abort_send_ack = true;
    return true;
}

static void handle_abort_cleanup(void)
{
    _lock_acquire(&s_ota_lock);
    s_state = OTA_STATE_ABORTING;
    uint32_t conn_gen = s_session_conn_gen;
    uint32_t wire_processed = s_wire_processed;
    uint32_t raw_written = s_raw_written;
    uint16_t drop_cnt = s_drop_cnt;
    bool send_ack = s_abort_send_ack;
    _lock_release(&s_ota_lock);

    cleanup_session_resources();
    if (s_output_locked) {
        device_safe_stop_outputs();
    }
    restore_wifi_after_failure();
    return_to_idle();

    if (send_ack) {
        ble_ota_link_info_t link;
        device_ble_ota_get_link_info(&link);
        if (link.conn_gen == conn_gen) {
            send_evt_ack(conn_gen, STATUS_ABORTED, wire_processed, raw_written,
                         0, drop_cnt, link.conn_interval);
        }
    }
}

static uint8_t write_raw(const uint8_t *buf, size_t len)
{
    if (mbedtls_sha256_update(&s_sha_ctx, buf, len) != 0) {
        ESP_LOGE(TAG, "SHA-256 update failed");
        return STATUS_FLASH_WRITE_ERR;
    }
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_ota_write(s_ota_handle, buf, len);
    s_flash_write_us += esp_timer_get_time() - t0;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
        return STATUS_FLASH_WRITE_ERR;
    }
    s_raw_written += len;
    return STATUS_OK;
}

static uint8_t process_chunk(const uint8_t *buf, uint16_t chunk_len)
{
    if (chunk_len == 0) {
        return STATUS_OK;
    }

    if (!s_compressed) {
        return chunk_len <= s_raw_size - s_raw_written ?
               write_raw(buf, chunk_len) : STATUS_FLASH_WRITE_ERR;
    }

    if (s_inflate_done) {
        ESP_LOGE(TAG, "Unexpected %u extra wire bytes after zlib DONE", (unsigned)chunk_len);
        return STATUS_INFLATE_ERR;
    }

    bool is_final_chunk = (s_wire_processed + (uint32_t)chunk_len == s_wire_size);
    size_t in_pos = 0;

    while (true) {
        if (is_abort_requested()) {
            return STATUS_ABORTED;
        }

        size_t in_bytes = (size_t)chunk_len - in_pos;
        size_t out_bytes = (size_t)TINFL_LZ_DICT_SIZE - s_dict_ofs;
        uint32_t decomp_flags = TINFL_FLAG_PARSE_ZLIB_HEADER;
        if (!is_final_chunk) {
            decomp_flags |= TINFL_FLAG_HAS_MORE_INPUT;
        }

        tinfl_status st = tinfl_decompress(
            s_inflator,
            buf + in_pos,
            &in_bytes,
            s_out_dict,
            s_out_dict + s_dict_ofs,
            &out_bytes,
            decomp_flags);

        in_pos += in_bytes;

        if (out_bytes > 0) {
            if (out_bytes > s_raw_size - s_raw_written) {
                ESP_LOGE(TAG, "Inflated overflow: %u + %u > %u",
                         (unsigned)s_raw_written, (unsigned)out_bytes, (unsigned)s_raw_size);
                return STATUS_INFLATE_ERR;
            }
            uint8_t status = write_raw(s_out_dict + s_dict_ofs, out_bytes);
            if (status != STATUS_OK) {
                return status;
            }
            s_dict_ofs = (s_dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
        }

        if (st == TINFL_STATUS_DONE) {
            if (!is_final_chunk || in_pos != chunk_len) {
                ESP_LOGE(TAG, "Zlib ended before the declared wire size");
                return STATUS_INFLATE_ERR;
            }
            s_inflate_done = true;
            break;
        } else if (st == TINFL_STATUS_HAS_MORE_OUTPUT) {
            if (in_bytes == 0 && out_bytes == 0) {
                ESP_LOGE(TAG, "tinfl stalled on HAS_MORE_OUTPUT");
                return STATUS_INFLATE_ERR;
            }
            continue;
        } else if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
            if (in_pos < (size_t)chunk_len && (in_bytes > 0 || out_bytes > 0)) {
                continue;
            }
            if (is_final_chunk || in_pos != chunk_len) {
                ESP_LOGE(TAG, "tinfl NEEDS_MORE_INPUT with incomplete chunk (in_pos=%u/%u)",
                         (unsigned)in_pos, (unsigned)chunk_len);
                return STATUS_INFLATE_ERR;
            }
            break;
        } else {
            ESP_LOGE(TAG, "tinfl_decompress error: %d (wire=%u, in_pos=%u/%u, final=%d)",
                     (int)st, (unsigned)s_wire_processed, (unsigned)in_pos,
                     (unsigned)chunk_len, (int)is_final_chunk);
            return STATUS_INFLATE_ERR;
        }
    }

    return STATUS_OK;
}

static bool release_wifi_mqtt_for_ota(void)
{
    s_saved_wifi_mode = WIFI_MODE_STA;
    if (esp_wifi_get_mode(&s_saved_wifi_mode) != ESP_OK || s_saved_wifi_mode == WIFI_MODE_NULL) {
        s_saved_wifi_mode = WIFI_MODE_STA;
    }
    memset(&s_saved_sta_cfg, 0, sizeof(s_saved_sta_cfg));
    s_has_saved_sta_cfg = esp_wifi_get_config(WIFI_IF_STA, &s_saved_sta_cfg) == ESP_OK &&
                          s_saved_sta_cfg.sta.ssid[0] != '\0';

    // Stop MQTT first while the Wi-Fi link is still up so live clients can disconnect cleanly
    // and bounded DNS/connect waits finish before tearing down Wi-Fi.
    esp_err_t mqtt_err = smqtt_stop_and_wait(5000);
    if (mqtt_err != ESP_OK) {
        ESP_LOGW(TAG, "MQTT did not stop for OTA: %s", esp_err_to_name(mqtt_err));
        return false;
    }

    esp_err_t stop_err = esp_wifi_stop();
    s_wifi_stopped = stop_err == ESP_OK;
    esp_err_t deinit_err = esp_wifi_deinit();
    s_wifi_deinited = deinit_err == ESP_OK;
    ESP_LOGI(TAG, "OTA transport teardown: mqtt=%s wifi_stop=%s wifi_deinit=%s heap=%u largest=%u",
             esp_err_to_name(mqtt_err), esp_err_to_name(stop_err), esp_err_to_name(deinit_err),
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return deinit_err == ESP_OK || deinit_err == ESP_ERR_WIFI_NOT_INIT;
}

static void request_fast_link(ble_ota_link_info_t link)
{
#if (BLE_50_FEATURE_SUPPORT == TRUE)
    esp_err_t phy_err = esp_ble_gap_set_preferred_phy(
        link.remote_bda,
        0,
        ESP_BLE_GAP_PHY_2M_PREF_MASK,
        ESP_BLE_GAP_PHY_2M_PREF_MASK,
        ESP_BLE_GAP_PHY_OPTIONS_NO_PREF);
    if (phy_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_ble_gap_set_preferred_phy failed: %s", esp_err_to_name(phy_err));
    }
#endif
    esp_err_t dle_err = esp_ble_gap_set_pkt_data_len(link.remote_bda, 251);
    if (dle_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_ble_gap_set_pkt_data_len(251) failed: %s", esp_err_to_name(dle_err));
    }
    esp_ble_conn_update_params_t conn_params = {0};
    memcpy(conn_params.bda, link.remote_bda, sizeof(esp_bd_addr_t));
    conn_params.min_int = 6;
    conn_params.max_int = 12;
    conn_params.latency = 0;
    conn_params.timeout = 400;
    esp_err_t ci_err = esp_ble_gap_update_conn_params(&conn_params);
    if (ci_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_ble_gap_update_conn_params failed: %s", esp_err_to_name(ci_err));
    }
}

static void fail_start(uint8_t status, uint32_t erase_ms)
{
    if (is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }
    _lock_acquire(&s_ota_lock);
    uint32_t conn_gen = s_session_conn_gen;
    _lock_release(&s_ota_lock);

    cleanup_session_resources();
    if (s_output_locked) {
        device_safe_stop_outputs();
    }
    restore_wifi_after_failure();
    return_to_idle();

    ble_ota_link_info_t link;
    device_ble_ota_get_link_info(&link);
    if (link.conn_gen == conn_gen) {
        send_evt_ready(conn_gen, status, link.mtu, 0, link.tx_phy, link.rx_phy,
                       link.conn_interval, erase_ms, (uint32_t)esp_get_free_heap_size());
    }
}

static void handle_start(void)
{
    _lock_acquire(&s_ota_lock);
    ota_start_req_t req = s_start_req;
    _lock_release(&s_ota_lock);

    ble_ota_link_info_t link;
    device_ble_ota_get_link_info(&link);
    if (link.conn_gen != s_session_conn_gen || is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }
    if (!ota_try_begin()) {
        fail_start(STATUS_BUSY, 0);
        return;
    }
    s_global_ota_locked = true;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        fail_start(STATUS_OTA_BEGIN_ERR, 0);
        return;
    }
    if (req.raw_size > part->size) {
        fail_start(STATUS_BAD_PARAM, 0);
        return;
    }
    s_wifi_owned = device_ble_try_lock_wifi();
    if (!s_wifi_owned) {
        fail_start(STATUS_BUSY, 0);
        return;
    }
    s_wifi_restart_on_failure = g_device_mode != MODE_BLE;
    if (!app_enter_ble_mode()) {
        fail_start(STATUS_BUSY, 0);
        return;
    }
    device_set_ota_output_lock(true);
    s_output_locked = true;
    device_safe_stop_outputs();
    if (!release_wifi_mqtt_for_ota()) {
        fail_start(STATUS_BUSY, 0);
        return;
    }
    if (is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }
    if ((req.flags & OTA_FLAG_FAST_LINK) && link.has_bda) {
        request_fast_link(link);
    }

    // Allocate the largest fixed blocks before trying a negotiated window.
    s_compressed = (req.flags & OTA_FLAG_COMPRESSED) != 0;
    if (s_compressed) {
        s_out_dict = heap_caps_malloc(TINFL_LZ_DICT_SIZE, MALLOC_CAP_8BIT);
        if (!s_out_dict) {
            fail_start(STATUS_NO_MEM, 0);
            return;
        }
        s_inflator = heap_caps_calloc(1, sizeof(*s_inflator), MALLOC_CAP_8BIT);
        if (!s_inflator) {
            fail_start(STATUS_NO_MEM, 0);
            return;
        }
        tinfl_init(s_inflator);
    }
    uint16_t win_size = req.window_size;
    if (win_size < OTA_WIN_MIN) {
        win_size = OTA_WIN_MIN;
    } else if (win_size > OTA_WIN_MAX) {
        win_size = OTA_WIN_MAX;
    }
    for (;;) {
        s_win_buf = heap_caps_malloc(win_size, MALLOC_CAP_8BIT);
        if (s_win_buf || win_size == OTA_WIN_MIN) {
            break;
        }
        uint16_t next_size = OTA_WIN_MIN;
        // Preserve the requested size on the first attempt, then use the
        // largest standard window smaller than the failed allocation.
        while (next_size * 2U < win_size) {
            next_size *= 2U;
        }
        win_size = next_size;
    }
    if (!s_win_buf) {
        fail_start(STATUS_NO_MEM, 0);
        return;
    }

    mbedtls_sha256_init(&s_sha_ctx);
    s_sha_active = true;
    if (mbedtls_sha256_starts(&s_sha_ctx, 0) != 0) {
        fail_start(STATUS_OTA_BEGIN_ERR, 0);
        return;
    }
    s_update_part = part;
    memcpy(s_expected_sha256, req.expected_sha256, sizeof(s_expected_sha256));
    s_dict_ofs = 0;
    s_inflate_done = false;
    s_flash_write_us = 0;
    s_min_free_heap = UINT32_MAX;
    sample_min_free_heap();

    if (is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }
    s_start_time_us = esp_timer_get_time();
    size_t begin_size = (req.flags & OTA_FLAG_SEQUENTIAL) ? OTA_WITH_SEQUENTIAL_WRITES : req.raw_size;
    esp_err_t err = esp_ota_begin(part, begin_size, &s_ota_handle);
    uint32_t erase_ms = (esp_timer_get_time() - s_start_time_us) / 1000;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        fail_start(STATUS_OTA_BEGIN_ERR, erase_ms);
        return;
    }
    s_ota_active = true;
    sample_min_free_heap();

    _lock_acquire(&s_ota_lock);
    s_raw_size = req.raw_size;
    s_wire_size = req.wire_size;
    s_window_size = win_size;
    s_expected_offset = 0;
    s_win_len = 0;
    s_waiting_for_sync = false;
    s_last_activity_us = esp_timer_get_time();
    s_state = OTA_STATE_RECEIVING;
    _lock_release(&s_ota_lock);

    if (is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }
    update_last_msg_time();
    device_ble_ota_get_link_info(&link);
    if (send_evt_ready(s_session_conn_gen, STATUS_OK, link.mtu, win_size, link.tx_phy, link.rx_phy,
                       link.conn_interval, erase_ms, (uint32_t)esp_get_free_heap_size()) != ESP_OK) {
        handle_abort_cleanup();
    }
}

static void handle_flush(void)
{
    _lock_acquire(&s_ota_lock);
    uint16_t chunk_len = s_flush_len;
    bool is_sync = s_flush_is_sync;
    _lock_release(&s_ota_lock);

    int64_t t0 = esp_timer_get_time();
    uint8_t status = process_chunk(s_win_buf, chunk_len);
    uint64_t dt_us = (uint64_t)(esp_timer_get_time() - t0);

    if (status == STATUS_ABORTED || is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }

    uint64_t flush_ms_u64 = chunk_len > 0 ? (dt_us / 1000ULL) : 0ULL;
    uint16_t flush_ms = (flush_ms_u64 > UINT16_MAX) ? UINT16_MAX : (uint16_t)flush_ms_u64;

    sample_min_free_heap();
    update_last_msg_time();

    ble_ota_link_info_t link;
    device_ble_ota_get_link_info(&link);

    if (status != STATUS_OK) {
        _lock_acquire(&s_ota_lock);
        uint32_t conn_gen = s_session_conn_gen;
        uint32_t wire_offset = s_wire_processed;
        uint32_t raw_written = s_raw_written;
        uint16_t drop_cnt = s_drop_cnt;
        _lock_release(&s_ota_lock);

        cleanup_session_resources();
        if (s_output_locked) {
            device_safe_stop_outputs();
        }
        restore_wifi_after_failure();
        return_to_idle();
        send_evt_ack(conn_gen, status, wire_offset, raw_written, flush_ms, drop_cnt,
                     link.conn_interval);
        return;
    }

    uint32_t wire_offset;
    uint32_t raw_written;
    uint16_t drop_cnt;

    _lock_acquire(&s_ota_lock);
    s_wire_processed += chunk_len;
    s_win_len = 0;
    s_flush_len = 0;
    s_flush_is_sync = false;
    s_expected_offset = s_wire_processed;
    s_waiting_for_sync = false;
    s_last_activity_us = esp_timer_get_time();
    wire_offset = s_wire_processed;
    raw_written = s_raw_written;
    drop_cnt = s_drop_cnt;
    if (s_sync_queued) {
        s_sync_queued = false;
        s_flush_is_sync = true;
        s_state = OTA_STATE_FLUSHING;
    } else if (s_finish_queued) {
        s_finish_queued = false;
        s_state = OTA_STATE_FINISHING;
    } else {
        s_state = OTA_STATE_RECEIVING;
    }
    _lock_release(&s_ota_lock);

    if (is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }

    send_evt_ack(s_session_conn_gen, is_sync ? STATUS_SYNC_RECOVERY : STATUS_OK,
                 wire_offset, raw_written, flush_ms, drop_cnt, link.conn_interval);
}

static void handle_finish(void)
{
    uint8_t done_status = STATUS_OK;

    if (s_wire_processed != s_wire_size || s_raw_written != s_raw_size) {
        ESP_LOGE(TAG, "Size mismatch: wire=%u/%u raw=%u/%u",
                 (unsigned)s_wire_processed, (unsigned)s_wire_size,
                 (unsigned)s_raw_written, (unsigned)s_raw_size);
        done_status = STATUS_SIZE_MISMATCH;
    } else if (s_compressed && !s_inflate_done) {
        done_status = STATUS_INFLATE_ERR;
    }

    if (done_status == STATUS_OK) {
        uint8_t actual_sha[32];
        int sha_err = mbedtls_sha256_finish(&s_sha_ctx, actual_sha);
        mbedtls_sha256_free(&s_sha_ctx);
        s_sha_active = false;
        if (sha_err != 0 || memcmp(actual_sha, s_expected_sha256, sizeof(actual_sha)) != 0) {
            ESP_LOGE(TAG, "SHA-256 mismatch!");
            done_status = STATUS_SHA256_MISMATCH;
        }
    }

    if (is_abort_requested()) {
        handle_abort_cleanup();
        return;
    }
    if (done_status == STATUS_OK) {
        esp_err_t err = esp_ota_end(s_ota_handle);
        s_ota_active = false;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
            done_status = STATUS_OTA_END_ERR;
        }
    }
    if (done_status == STATUS_OK) {
        char found_sku[32] = {0};
        esp_err_t sku_err = ota_verify_partition_sku(s_update_part, found_sku, sizeof(found_sku));
        if (sku_err != ESP_OK) {
            ESP_LOGE(TAG, "Reject OTA boot switch: SKU check failed (%s), expected=%s found=%s",
                     esp_err_to_name(sku_err), DEVICE_TYPE_NAME,
                     found_sku[0] ? found_sku : "<missing>");
            done_status = (sku_err == ESP_ERR_INVALID_VERSION || sku_err == ESP_ERR_NOT_FOUND)
                              ? STATUS_DEVICE_MISMATCH
                              : STATUS_OTA_END_ERR;
        }
    }

    // Once boot selection begins, an abort cannot undo a successful commit
    // except an emergency physical-safety abort.
    _lock_acquire(&s_ota_lock);
    bool timed_out = request_timeout_abort_locked();
    bool aborted = s_abort_requested || s_emergency_abort_requested;
    if (!aborted && done_status == STATUS_OK) {
        s_state = OTA_STATE_REBOOTING;
    }
    _lock_release(&s_ota_lock);
    if (timed_out) {
        ESP_LOGW(TAG, "BLE OTA session timed out before commit");
    }
    if (aborted) {
        handle_abort_cleanup();
        return;
    }
    if (done_status == STATUS_OK) {
        esp_err_t err = esp_ota_set_boot_partition(s_update_part);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
            done_status = STATUS_SET_BOOT_ERR;
        } else {
            _lock_acquire(&s_ota_lock);
            bool emg_abort = s_emergency_abort_requested;
            _lock_release(&s_ota_lock);
            if (emg_abort) {
                ESP_LOGW(TAG, "BLE OTA aborted after set_boot by emergency safety request; reverting boot partition");
                const esp_partition_t *running = esp_ota_get_running_partition();
                if (running) {
                    esp_err_t revert_err = esp_ota_set_boot_partition(running);
                    if (revert_err != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to revert boot partition: %s", esp_err_to_name(revert_err));
                    }
                }
                done_status = STATUS_ABORTED;
            }
        }
    }

    sample_min_free_heap();

    uint32_t total_device_ms = (uint32_t)((esp_timer_get_time() - s_start_time_us) / 1000ULL);
    uint32_t flash_write_ms = (uint32_t)(s_flash_write_us / 1000ULL);
    uint32_t min_free_heap = s_min_free_heap;
    _lock_acquire(&s_ota_lock);
    uint32_t conn_gen = s_session_conn_gen;
    uint16_t drop_cnt = s_drop_cnt;
    _lock_release(&s_ota_lock);

    ble_ota_link_info_t link;
    device_ble_ota_get_link_info(&link);

    // Release the OTA handle and buffers before notifying the peer.
    cleanup_session_resources();
    if (done_status != STATUS_OK) {
        if (s_output_locked) {
            device_safe_stop_outputs();
        }
        restore_wifi_after_failure();
        return_to_idle();
    }

    ESP_LOGI(TAG, "OTA DONE: status=0x%02x total=%ums flash=%ums min_heap=%u drops=%u phy=%u/%u",
             done_status, (unsigned)total_device_ms, (unsigned)flash_write_ms,
             (unsigned)min_free_heap, (unsigned)drop_cnt,
             (unsigned)link.tx_phy, (unsigned)link.rx_phy);

    send_evt_done(conn_gen, done_status, total_device_ms, flash_write_ms, min_free_heap,
                  drop_cnt, link.tx_phy, link.rx_phy);

    if (done_status == STATUS_OK) {
        for (int i = 0; i < 5; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            _lock_acquire(&s_ota_lock);
            bool emg_abort = s_emergency_abort_requested;
            _lock_release(&s_ota_lock);
            if (emg_abort) {
                ESP_LOGW(TAG, "BLE OTA reboot cancelled by emergency safety request; reverting boot partition");
                const esp_partition_t *running = esp_ota_get_running_partition();
                if (running) {
                    esp_err_t revert_err = esp_ota_set_boot_partition(running);
                    if (revert_err != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to revert boot partition: %s", esp_err_to_name(revert_err));
                    }
                }
                if (s_output_locked) {
                    device_safe_stop_outputs();
                }
                restore_wifi_after_failure();
                return_to_idle();
                return;
            }
        }
        esp_restart();
    }
}

static void ble_ota_task(void *arg)
{
    (void)arg;
    for (;;) {
        _lock_acquire(&s_ota_lock);
        bool timed_out = request_timeout_abort_locked();
        ota_state_t state = s_abort_requested ? OTA_STATE_ABORTING : s_state;
        if (state == OTA_STATE_IDLE) {
            s_ota_task = NULL;
            _lock_release(&s_ota_lock);
            vTaskDelete(NULL);
            return;
        }
        _lock_release(&s_ota_lock);

        if (timed_out) {
            ESP_LOGW(TAG, "BLE OTA session timed out");
        }
        switch (state) {
            case OTA_STATE_ABORTING:
                handle_abort_cleanup();
                break;
            case OTA_STATE_STARTING:
                handle_start();
                break;
            case OTA_STATE_FLUSHING:
                handle_flush();
                break;
            case OTA_STATE_FINISHING:
                handle_finish();
                break;
            case OTA_STATE_RECEIVING:
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
                break;
            default:
                break;
        }
    }
}

// Caller holds s_ota_lock so the worker cannot delete itself before the wake.
static void wake_worker_locked(void)
{
    if (s_ota_task) {
        xTaskNotifyGive(s_ota_task);
    }
}

static void handle_start_command(const uint8_t *data, uint32_t conn_gen)
{
    ble_ota_link_info_t link;
    device_ble_ota_get_link_info(&link);
    if (link.conn_gen != conn_gen) {
        return;
    }

    ota_start_req_t req = {0};
    uint8_t status = STATUS_BAD_PARAM;
    req.flags = data[1];
    req.window_size = get_u16_le(data + 2);
    req.raw_size = get_u32_le(data + 4);
    req.wire_size = get_u32_le(data + 8);
    memcpy(req.expected_sha256, data + 12, sizeof(req.expected_sha256));
    _lock_acquire(&s_ota_lock);
    if (req.raw_size > 0 && req.wire_size > 0 &&
        ((req.flags & OTA_FLAG_COMPRESSED) || req.wire_size == req.raw_size) &&
        !(req.flags & ~(OTA_FLAG_COMPRESSED | OTA_FLAG_SEQUENTIAL | OTA_FLAG_FAST_LINK))) {
        if (s_state != OTA_STATE_IDLE) {
            status = STATUS_BUSY;
        } else {
            s_start_req = req;
            s_abort_requested = false;
            s_emergency_abort_requested = false;
            s_abort_send_ack = false;
            s_wire_processed = s_raw_written = 0;
            s_drop_cnt = 0;
            s_session_conn_gen = conn_gen;
            s_session_start_us = s_last_activity_us = esp_timer_get_time();
            s_state = OTA_STATE_STARTING;
            if (!s_ota_task && xTaskCreate(ble_ota_task, "ble_ota", OTA_TASK_STACK_SIZE,
                                          NULL, OTA_TASK_PRIO, &s_ota_task) != pdPASS) {
                s_state = OTA_STATE_IDLE;
                s_session_conn_gen = 0;
                s_session_start_us = s_last_activity_us = 0;
                status = STATUS_NO_MEM;
            } else {
                status = STATUS_OK;
                wake_worker_locked();
            }
        }
    }
    _lock_release(&s_ota_lock);
    if (status != STATUS_OK) {
        send_evt_ready(conn_gen, status, link.mtu, 0, link.tx_phy, link.rx_phy,
                       link.conn_interval, 0, (uint32_t)esp_get_free_heap_size());
    }
}

bool ble_ota_is_active(void)
{
    _lock_acquire(&s_ota_lock);
    bool active = s_state != OTA_STATE_IDLE;
    _lock_release(&s_ota_lock);
    return active;
}

esp_gatt_status_t ble_ota_validate_ctrl_write(const uint8_t *data, uint16_t len)
{
    if (!data || len == 0 || len > BLE_OTA_CTRL_MAX_LEN) {
        return ESP_GATT_INVALID_ATTR_LEN;
    }
    switch (data[0]) {
        case CMD_START:
            return len == CMD_START_LEN ? ESP_GATT_OK : ESP_GATT_INVALID_ATTR_LEN;
        case CMD_FINISH:
        case CMD_SYNC:
        case CMD_ABORT:
        case CMD_LINK_INFO:
            return len == 1 ? ESP_GATT_OK : ESP_GATT_INVALID_ATTR_LEN;
        default:
            return ESP_GATT_REQ_NOT_SUPPORTED;
    }
}

void ble_ota_on_ctrl_write(const uint8_t *data, uint16_t len, uint32_t conn_gen)
{
    if (!conn_gen || ble_ota_validate_ctrl_write(data, len) != ESP_GATT_OK) {
        return;
    }
    if (data[0] == CMD_START) {
        handle_start_command(data, conn_gen);
        return;
    }

    bool idle_abort = false;
    _lock_acquire(&s_ota_lock);
    if (data[0] == CMD_LINK_INFO) {
        if (s_state != OTA_STATE_IDLE && s_session_conn_gen == conn_gen && !s_abort_requested) {
            s_last_activity_us = esp_timer_get_time();
        }
        _lock_release(&s_ota_lock);
        send_evt_link(conn_gen);
        return;
    }
    if (s_state != OTA_STATE_IDLE && s_session_conn_gen != conn_gen) {
        _lock_release(&s_ota_lock);
        return;
    }
    if (s_state != OTA_STATE_IDLE && !s_abort_requested &&
        (data[0] == CMD_FINISH || data[0] == CMD_SYNC)) {
        s_last_activity_us = esp_timer_get_time();
    }
    switch (data[0]) {
        case CMD_FINISH:
            if (s_state == OTA_STATE_RECEIVING) {
                s_state = OTA_STATE_FINISHING;
            } else if (s_state == OTA_STATE_FLUSHING) {
                s_finish_queued = true;
            }
            break;
        case CMD_SYNC:
            if (s_state == OTA_STATE_RECEIVING) {
                s_flush_len = s_win_len;
                s_flush_is_sync = true;
                s_state = OTA_STATE_FLUSHING;
            } else if (s_state == OTA_STATE_FLUSHING) {
                s_sync_queued = true;
            }
            break;
        case CMD_ABORT:
            idle_abort = s_state == OTA_STATE_IDLE;
            if (!idle_abort && s_state != OTA_STATE_REBOOTING && !s_abort_requested) {
                s_abort_requested = true;
                s_abort_send_ack = true;
            }
            break;
        default:
            break;
    }
    wake_worker_locked();
    _lock_release(&s_ota_lock);
    if (idle_abort) {
        ble_ota_link_info_t link;
        device_ble_ota_get_link_info(&link);
        send_evt_ack(conn_gen, STATUS_ABORTED, 0, 0, 0, 0, link.conn_interval);
    }
}

// Called directly from ESP_GATTS_WRITE_EVT. Keep packet reception log-free.
void ble_ota_on_data_write(const uint8_t *data, uint16_t len, uint32_t conn_gen)
{
    _lock_acquire(&s_ota_lock);
    if (s_session_conn_gen != conn_gen || s_abort_requested ||
        (s_state != OTA_STATE_RECEIVING && s_state != OTA_STATE_FLUSHING)) {
        _lock_release(&s_ota_lock);
        return;
    }

    // Subtraction keeps both the window calculation and packet bounds safe
    // even if wire_size was UINT32_MAX.
    uint32_t remaining = s_wire_size - s_wire_processed;
    uint32_t win_size = remaining < s_window_size ? remaining : s_window_size;
    if (s_state == OTA_STATE_RECEIVING && !s_waiting_for_sync &&
        data && len > 4 && len <= BLE_OTA_DATA_MAX_LEN &&
        get_u32_le(data) == s_expected_offset && len - 4U <= win_size - s_win_len) {
        uint16_t payload_len = len - 4U;
        memcpy(s_win_buf + s_win_len, data + 4, payload_len);
        s_win_len += payload_len;
        s_expected_offset += payload_len;
        s_last_activity_us = esp_timer_get_time();
        if (s_win_len == win_size) {
            s_flush_len = s_win_len;
            s_flush_is_sync = false;
            s_state = OTA_STATE_FLUSHING;
            wake_worker_locked();
        }
    } else {
        if (s_drop_cnt < UINT16_MAX) {
            ++s_drop_cnt;
        }
        if (s_state == OTA_STATE_RECEIVING) {
            s_waiting_for_sync = true;
        }
    }
    _lock_release(&s_ota_lock);
}

void ble_ota_on_disconnect(uint32_t conn_gen)
{
    _lock_acquire(&s_ota_lock);
    if (s_state != OTA_STATE_IDLE && s_state != OTA_STATE_REBOOTING &&
        (conn_gen == 0 || conn_gen == s_session_conn_gen)) {
        s_abort_requested = true;
        s_abort_send_ack = false;
        wake_worker_locked();
    }
    _lock_release(&s_ota_lock);
}

void ble_ota_request_emergency_abort(void)
{
    bool requested = false;
    _lock_acquire(&s_ota_lock);
    if (s_state != OTA_STATE_IDLE) {
        if (!s_emergency_abort_requested) {
            s_emergency_abort_requested = true;
            requested = true;
        }
        if (s_state != OTA_STATE_REBOOTING && !s_abort_requested) {
            s_abort_requested = true;
            s_abort_send_ack = true;
            wake_worker_locked();
        }
    }
    _lock_release(&s_ota_lock);
    if (requested) {
        ESP_LOGW(TAG, "Emergency safety abort requested for active BLE OTA");
    }
}
