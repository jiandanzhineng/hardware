idf_component_register(
  SRCS "device_ble_service.c" "ble_ota.c"
  INCLUDE_DIRS "include"
  REQUIRES "base_device" "esp_wifi" "bt" "json" "smqtt"
  PRIV_REQUIRES "esp_hw_support" "freertos" "app_update" "mbedtls" "esp_rom" "esp_timer" "ota_update"
)

